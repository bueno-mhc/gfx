// What the GPU backend's water shows (docs/water-design.md A9 to A11), on each GPU of the machine with the Vulkan validation
// layers: the surface a renderer draws is the cells' water, without cracks between tiles of different levels; curtains hang
// where water falls over weirs and drops; places asked for find the water of the step; each heatmap shows what it names, the
// fluxes of the two sides of every seam are the same, a lake at rest has no residual; what is off records no pass; and the
// simulation is the same, to the last bit, whatever is shown. A test shader reads it all through gfx/physics/water.glsl.
#include "water_test.hpp"

import gfx.profiler;
import gfx.physics.debug_draw;
import gfx.tests.water_shaders;

namespace
{

using namespace gfx::physics;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::Vector3;
using gpu::WaterPoint;

constexpr std::uint32_t GRID = WATER_TILE_CELLS + 1;

/// A tile a renderer draws (GfxWaterTile).
struct DrawnTile
{
    WaterPoint minimum{};
    float cell_size = 0.0F;
    std::uint32_t level = 0;
    std::uint32_t first_vertex = 0;
    std::uint32_t cells = 0;
    std::uint32_t first_cell = 0;
    std::uint32_t slot = 0;
};
static_assert(sizeof(DrawnTile) == WATER_RENDER_TILE_WORDS * sizeof(std::uint32_t));

/// A vertex of its surface, as it is stored.
struct DrawnVertex
{
    float surface = 0.0F;
    std::uint32_t slope = 0;
    std::uint32_t velocity = 0;
    std::uint32_t deep = 0;
    std::uint32_t shares = 0;

    static auto halves(std::uint32_t word) -> std::array<float, 2>
    {
        return {static_cast<float>(std::bit_cast<std::float16_t>(static_cast<std::uint16_t>(word & 0xFFFFU))),
                static_cast<float>(std::bit_cast<std::float16_t>(static_cast<std::uint16_t>(word >> 16U)))};
    }
    [[nodiscard]] auto depth() const -> float
    {
        return halves(deep)[0];
    }
    [[nodiscard]] auto shore() const -> float
    {
        return static_cast<float>(shares & 0xFFU) / 255.0F;
    }
    [[nodiscard]] auto wet() const -> float
    {
        return static_cast<float>((shares >> 8U) & 0xFFU) / 255.0F;
    }
};
static_assert(sizeof(DrawnVertex) == WATER_VERTEX_WORDS * sizeof(std::uint32_t));

struct DrawnCurtain
{
    WaterPoint center{};
    WaterPoint toward{};
    float width = 0.0F;
    float top = 0.0F;
    float bottom = 0.0F;
    float speed = 0.0F;
    float depth = 0.0F;
    float gravity = 0.0F;
    std::array<float, 2> reserved{};
};
static_assert(sizeof(DrawnCurtain) == WATER_CURTAIN_WORDS * sizeof(std::uint32_t));

struct LineVertex
{
    Vector3 position{};
    std::uint32_t color = 0;
};
static_assert(sizeof(LineVertex) == WATER_LINE_WORDS * sizeof(std::uint32_t));

/// The heatmaps, in the order they win in.
constexpr std::array HEATMAPS{WaterDebugView::LOD_LEVELS, WaterDebugView::OBSTACLE_FLAGS, WaterDebugView::POROSITY,     WaterDebugView::FORM_DRAG,
                              WaterDebugView::HEIGHT,     WaterDebugView::SURFACE,        WaterDebugView::FROUDE,       WaterDebugView::WET_DRY,
                              WaterDebugView::CFL,        WaterDebugView::BODY_SOURCES,   WaterDebugView::WELL_BALANCED_RESIDUAL, WaterDebugView::NAN_OVERLAY,
                              WaterDebugView::RIPPLES};

/// The views that are lines, but for those made on the GPU.
constexpr std::array CPU_LINES{WaterDebugView::QUADTREE,       WaterDebugView::LOD_SEAMS,           WaterDebugView::LOD_REFINEMENT_TRIGGERS, WaterDebugView::TILE_ACTIVITY,
                               WaterDebugView::VERTICAL_OVERLAP, WaterDebugView::FLOOD_ENVELOPE,    WaterDebugView::BOUNDARY_CONDITIONS,     WaterDebugView::BUOYANCY_FORCES,
                               WaterDebugView::SUBMERGED_VOLUME, WaterDebugView::ADDED_MASS};

/// Every bit of the enumeration.
auto
every_view() -> WaterDebugView
{
    WaterDebugView views = WaterDebugView::NONE;
    for (const auto& enumerator : gfx::EnumerationTraits<WaterDebugView>::NAMES)
    {
        views = views | enumerator.value;
    }
    return views;
}

/// The water of a place, as the tiles read back hold it.
struct Found
{
    const gpu::WaterTileContents* tile = nullptr;
    std::size_t cell = 0;
    float center_x = 0.0F;
    float center_z = 0.0F;

    [[nodiscard]] auto displaced() const -> float
    {
        return tile->displacements[cell];
    }
    [[nodiscard]] auto depth() const -> float
    {
        return tile->depths[cell];
    }
    [[nodiscard]] auto ground() const -> float
    {
        return tile->floors[cell];
    }
    [[nodiscard]] auto surface() const -> float
    {
        return ground() + displaced() + depth();
    }
    [[nodiscard]] auto is_wet() const -> bool
    {
        return tile != nullptr && (depth() > 2.0F * WATER_DEFAULT_DRY_DEPTH || displaced() > 0.0F);
    }
    [[nodiscard]] auto velocity() const -> WaterPoint
    {
        const float held = std::max(depth(), 2.0F * WATER_DEFAULT_DRY_DEPTH);
        const float scale = depth() > WATER_DEFAULT_DRY_DEPTH ? 2.0F * depth() / (depth() * depth() + held * held) : 0.0F;
        return {.x = tile->momenta_x[cell] * scale, .z = tile->momenta_z[cell] * scale};
    }
    [[nodiscard]] auto open() const -> float
    {
        return std::min(tile->open_x[cell], tile->open_z[cell]);
    }
};

/// The tiles read back, found by place.
class Ground
{
public:
    explicit Ground(const std::vector<gpu::WaterTileContents>& tiles)
        : m_tiles{&tiles}
    {
    }

    [[nodiscard]] auto at(float x,
                          float z) const -> Found
    {
        for (const gpu::WaterTileContents& tile : *m_tiles)
        {
            const float place_x = (x - tile.minimum_x) / tile.cell_size;
            const float place_z = (z - tile.minimum_z) / tile.cell_size;
            if (place_x >= 0.0F && place_z >= 0.0F && place_x < static_cast<float>(tile.cells_x) && place_z < static_cast<float>(tile.cells_z))
            {
                const auto cell_x = static_cast<std::size_t>(place_x);
                const auto cell_z = static_cast<std::size_t>(place_z);
                return {.tile = &tile,
                        .cell = cell_z * WATER_TILE_CELLS + cell_x,
                        .center_x = tile.minimum_x + (static_cast<float>(cell_x) + 0.5F) * tile.cell_size,
                        .center_z = tile.minimum_z + (static_cast<float>(cell_z) + 0.5F) * tile.cell_size};
            }
        }
        return {};
    }

private:
    const std::vector<gpu::WaterTileContents>* m_tiles;
};

/// A world with a water and what is in it.
struct Valley
{
    std::unique_ptr<PhysicsWorld> world{};
    std::vector<std::unique_ptr<RigidBody>> bodies{};
    std::vector<std::unique_ptr<Collider>> colliders{};
    std::unique_ptr<gpu::Water> water{};

    Valley() = default;
    Valley(Valley&&) = default;
    auto operator=(Valley&&) -> Valley& = delete;
    Valley(const Valley&) = delete;
    auto operator=(const Valley&) -> Valley& = delete;
    ~Valley()
    {
        water.reset();
        colliders.clear();
        bodies.clear();
        world.reset();
    }

    void put(std::shared_ptr<const Shape> shape,
             const RigidBodyDescription& body,
             float density = 500.0F)
    {
        bodies.push_back(world->create_rigid_body(body));
        colliders.push_back(bodies.back()->add_collider({.shape = std::move(shape), .density = density}));
    }
};

/// What a shader finds in a water's buffers (water_probe.comp).
struct ProbePush
{
    std::uint32_t tiles = 0;
    std::uint32_t vertices = 0;
    std::uint32_t curtains = 0;
    std::uint32_t heat = 0;
    std::uint32_t lines = 0;
    std::uint32_t results = 0;
    std::uint32_t tile = 0;
    std::uint32_t count = 0;
};

class GpuXpbdWaterViewsTest : public WaterTest
{
protected:
    /// A river down a valley of 128 m x 32 m, over a cliff at x = 8 into a long pool: an inflow and an outlet, a region, a fence of
    /// thin posts and a block in the river, a slab under the pool's water, a ball and a crate afloat; tiles of three levels.
    auto valley() -> Valley
    {
        Valley made;
        made.world = world();
        made.water = gpu::create_water(*made.world, {.domain = {.minimum_x = -32.0F, .minimum_z = -16.0F, .size_x = 128.0F, .size_z = 32.0F},
                                                     .coarsest_level = 2,
                                                     .influence_cells = 4,
                                                     .coarsen_delay = 0.1F,
                                                     .debug_name = "valley"});
        gpu::Bathymetry bed{.minimum_x = -32.25F, .minimum_z = -16.25F, .spacing = 0.5F, .count_x = 258, .count_z = 66};
        for (std::uint32_t z = 0; z < bed.count_z; ++z)
        {
            for (std::uint32_t x = 0; x < bed.count_x; ++x)
            {
                const float at_x = bed.minimum_x + static_cast<float>(x) * bed.spacing;
                const float at_z = bed.minimum_z + static_cast<float>(z) * bed.spacing;
                bed.heights.push_back(at_x < 8.0F ? -0.01F * at_x + 0.5F * std::max(0.0F, std::abs(at_z) - 11.0F) : -3.0F);
            }
        }
        made.water->set_bathymetry(bed);
        made.water->fill({.area = rectangle(-33.0F, -17.0F, 8.0F, 17.0F), .level = 1.0F, .velocity = {.x = 0.7F}});
        made.water->fill({.area = rectangle(8.0F, -17.0F, 97.0F, 17.0F), .level = -0.75F});
        (void)made.water->add_region({.mode = WaterRegionMode::RIVER, .area = rectangle(-33.0F, -17.0F, 8.0F, 17.0F), .flood_level = 1.5F});
        (void)made.water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, -8.0F}, .second = {-32.0F, 8.0F}, .discharge = 16.0F});
        (void)made.water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {96.0F, -8.0F}, .second = {96.0F, 8.0F}, .level = -0.75F, .sponge_width = 3.0F});
        for (int post = 0; post < 12; ++post)
        {
            made.put(make_shape(BoxShape{.half_extents = {0.04F, 2.0F, 0.04F}}), {.kind = BodyKind::STATIC, .pose = {.position = {-12.0F, 1.0F, -6.0F + static_cast<float>(post)}}});
        }
        made.put(make_shape(BoxShape{.half_extents = {1.0F, 2.0F, 1.0F}}), {.kind = BodyKind::STATIC, .pose = {.position = {-20.0F, 1.0F, 2.0F}}});
        made.put(make_shape(BoxShape{.half_extents = {1.5F, 0.5F, 1.5F}}), {.kind = BodyKind::STATIC, .pose = {.position = {20.0F, -2.5F, 0.0F}}});
        made.put(make_shape(SphereShape{.radius = 0.5F}), {.pose = {.position = {-6.0F, 1.2F, 0.0F}}});
        made.put(make_shape(BoxShape{.half_extents = {0.5F, 0.4F, 0.5F}}), {.pose = {.position = {14.0F, -0.4F, 3.0F}}});
        return made;
    }

    /// @p count elements of a buffer a water shows, from the first.
    template<class Element>
    auto shown(const gpu::WaterBuffer& buffer,
               std::size_t count) -> std::vector<Element>
    {
        if (count == 0)
        {
            return {};
        }
        const std::uint64_t size = count * sizeof(Element);
        const std::unique_ptr<gfx::Buffer> readback =
            m_device->create_buffer({.size = size, .usage = gfx::BufferUsage::TRANSFER_DESTINATION, .location = gfx::MemoryLocation::HOST_READBACK});
        VulkanDeviceTest::run([&](gfx::GraphicsRecorder& recorder) {
            const gfx::GlobalMemoryBarrier before{.source_stages = gfx::PipelineStage::ALL_COMMANDS,
                                                  .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                                  .destination_stages = gfx::PipelineStage::TRANSFER,
                                                  .destination_access = gfx::MemoryAccess::TRANSFER_READ};
            recorder.barrier({.memory_barriers = std::span{&before, 1}});
            const std::array regions{gfx::BufferCopyRegion{.size = size}};
            recorder.copy_buffer(buffer.buffer, readback->handle(), regions);
            const std::array after{gfx::buffer_barrier(readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
            recorder.barrier({.buffer_barriers = after});
        });
        readback->invalidate_mapped_range();
        std::vector<Element> elements(count);
        std::memcpy(elements.data(), readback->mapped_memory().data(), size);
        return elements;
    }

    auto tiles_of(const gpu::WaterRenderData& data) -> std::vector<DrawnTile>
    {
        return shown<DrawnTile>(data.tiles, data.tile_count);
    }

    auto vertices_of(const gpu::WaterRenderData& data) -> std::vector<DrawnVertex>
    {
        return shown<DrawnVertex>(data.vertices, std::size_t{data.tile_count} * GRID * GRID);
    }

    /// The curtains of a step, how many their draw says.
    auto curtains_of(const gpu::WaterRenderData& data) -> std::vector<DrawnCurtain>
    {
        const std::vector<std::uint32_t> arguments = shown<std::uint32_t>(data.curtain_arguments, 4);
        EXPECT_EQ(arguments[0], 6 * WATER_CURTAIN_SEGMENTS);
        EXPECT_EQ(arguments[2], 0U);
        EXPECT_EQ(arguments[3], 0U);
        EXPECT_LE(arguments[1], WATER_MAXIMUM_CURTAINS);
        return shown<DrawnCurtain>(data.curtains, std::min(arguments[1], WATER_MAXIMUM_CURTAINS));
    }
};

TEST_P(GpuXpbdWaterViewsTest, TheSurfaceDrawnIsTheWaterOfTheCells)
{
    // Every vertex: the mean of the wet cells of the four quarters around it, whatever tiles they are in; its slope the
    // surface's, its velocity the water's.
    const Valley scene = valley();
    scene.water->set_rendering(true);
    run(*scene.world, 60);
    const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
    const gpu::WaterRenderData data = scene.water->render_data();
    ASSERT_EQ(data.step, 60U);
    ASSERT_EQ(data.tile_count, contents.size());
    const std::vector<DrawnTile> tiles = tiles_of(data);
    const std::vector<DrawnVertex> vertices = vertices_of(data);
    const Ground ground{contents};
    std::set<std::uint32_t> levels;
    std::uint32_t wet_vertices = 0;
    std::uint32_t dry_vertices = 0;
    std::uint32_t compared = 0;
    float steepest = 0.0F;
    for (std::size_t index = 0; index < tiles.size(); ++index)
    {
        const DrawnTile& tile = tiles[index];
        const gpu::WaterTileContents& read = contents[index];
        ASSERT_EQ(tile.minimum, (WaterPoint{.x = read.minimum_x, .z = read.minimum_z}));
        ASSERT_EQ(tile.cell_size, read.cell_size);
        ASSERT_EQ(tile.level, read.level);
        ASSERT_EQ(tile.cells, read.cells_x | read.cells_z << 16U);
        ASSERT_EQ(tile.first_vertex, index * GRID * GRID * WATER_VERTEX_WORDS);
        ASSERT_EQ(tile.first_cell, index * WATER_TILE_CELLS * WATER_TILE_CELLS);
        levels.insert(tile.level);
        for (std::uint32_t place = 0; place < GRID * GRID; ++place)
        {
            // (Those on an edge may lie on a coarser tile's: the test of the cracks.)
            const std::uint32_t x = place % GRID;
            const std::uint32_t z = place / GRID;
            if (x == 0 || z == 0 || x >= read.cells_x || z >= read.cells_z)
            {
                continue;
            }
            const DrawnVertex& vertex = vertices[index * GRID * GRID + place];
            float wet = 0.0F;
            float surface = 0.0F;
            float depth = 0.0F;
            WaterPoint discharge{};
            std::array<float, 4> heights{};
            for (int quarter = 0; quarter < 4; ++quarter)
            {
                const float at_x = tile.minimum.x + (static_cast<float>(x) + (quarter % 2 == 0 ? -0.25F : 0.25F)) * tile.cell_size;
                const float at_z = tile.minimum.z + (static_cast<float>(z) + (quarter / 2 == 0 ? -0.25F : 0.25F)) * tile.cell_size;
                const Found cell = ground.at(at_x, at_z);
                if (cell.is_wet())
                {
                    wet += 1.0F;
                    heights[static_cast<std::size_t>(quarter)] = cell.surface();
                    surface += cell.surface();
                    depth += cell.depth();
                    discharge.x += cell.depth() * cell.velocity().x;
                    discharge.z += cell.depth() * cell.velocity().z;
                }
            }
            ASSERT_NEAR(vertex.wet(), 0.25F * wet, 1e-2F) << "tile " << index << ", vertex " << x << ", " << z;
            if (wet == 0.0F)
            {
                ++dry_vertices;
                EXPECT_EQ(vertex.depth(), 0.0F);
                continue;
            }
            ++wet_vertices;
            ASSERT_NEAR(vertex.surface, surface / wet, 1e-5F) << "tile " << index << ", vertex " << x << ", " << z;
            ASSERT_NEAR(vertex.depth(), 0.25F * depth, 2e-3F);
            if (wet == 4.0F)
            {
                const std::array<float, 2> slope = DrawnVertex::halves(vertex.slope);
                const float along_x = 0.5F * (heights[1] + heights[3] - heights[0] - heights[2]) / tile.cell_size;
                const float along_z = 0.5F * (heights[2] + heights[3] - heights[0] - heights[1]) / tile.cell_size;
                steepest = std::max({steepest, std::abs(along_x), std::abs(along_z)});
                ASSERT_NEAR(slope[0], along_x, 1e-4F + 2e-3F * std::abs(along_x)) << "tile " << index << ", vertex " << x << ", " << z;
                ASSERT_NEAR(slope[1], along_z, 1e-4F + 2e-3F * std::abs(along_z)) << "tile " << index << ", vertex " << x << ", " << z;
            }
            if (depth > 0.4F)
            {
                ++compared;
                const std::array<float, 2> velocity = DrawnVertex::halves(vertex.velocity);
                ASSERT_NEAR(velocity[0], discharge.x / depth, 5e-3F) << "tile " << index << ", vertex " << x << ", " << z;
                ASSERT_NEAR(velocity[1], discharge.z / depth, 5e-3F);
                const float speed = std::hypot(velocity[0], velocity[1]);
                ASSERT_NEAR(DrawnVertex::halves(vertex.deep)[1], speed / std::sqrt(GRAVITY * 0.25F * depth), 1e-2F);
            }
            // Beside dry ground the shore is near; in the middle of the pool it is not.
            if (wet < 4.0F)
            {
                EXPECT_GT(vertex.shore(), 0.9F);
            }
        }
    }
    EXPECT_GE(levels.size(), 2U);
    EXPECT_GT(wet_vertices, 1000U);
    EXPECT_GT(dry_vertices, 100U);
    EXPECT_GT(compared, 1000U);
    EXPECT_GT(steepest, 0.05F);

    // A frame may still draw this step while the next one is made: it is written elsewhere, this one stays as it was.
    run(*scene.world, 1);
    const gpu::WaterRenderData next = scene.water->render_data();
    EXPECT_EQ(next.step, 61U);
    EXPECT_NE(next.copy, data.copy);
    for (const auto member : {&gpu::WaterRenderData::tiles, &gpu::WaterRenderData::vertices, &gpu::WaterRenderData::curtains, &gpu::WaterRenderData::curtain_arguments})
    {
        EXPECT_NE((next.*member).buffer, (data.*member).buffer);
    }
    const std::vector<DrawnVertex> still = vertices_of(data);
    EXPECT_EQ(std::memcmp(still.data(), vertices.data(), vertices.size() * sizeof(DrawnVertex)), 0);
    run(*scene.world, 1);
    EXPECT_EQ(scene.water->render_data().vertices.buffer, data.vertices.buffer) << "a third copy";
}

TEST_P(GpuXpbdWaterViewsTest, NoCrackOpensBetweenTiles)
{
    // The vertices several tiles share are at the same height, to the bit; those of a finer tile in the middle of a coarser
    // one's edge lie on that edge. (A pier in the pool, north of its middle, and a step of water across it: finer tiles beside
    // coarser ones along x and along z, the surface sloped along both edges.)
    Valley scene = valley();
    scene.put(make_shape(BoxShape{.half_extents = {0.5F, 3.0F, 0.5F}}), {.kind = BodyKind::STATIC, .pose = {.position = {44.0F, -1.0F, 4.0F}}});
    scene.water->fill({.area = rectangle(43.0F, -17.0F, 50.0F, 17.0F), .level = -0.25F});
    scene.water->set_rendering(true);
    std::uint32_t shared = 0;
    std::array<std::uint32_t, 2> hanging{};                  // along z, along x:
    std::array<std::uint32_t, 2> where_it_matters{}; // those whose own four cells give another height
    for (int round = 0; round < 3; ++round)
    {
        run(*scene.world, 20);
        const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
        const Ground ground{contents};
        const gpu::WaterRenderData data = scene.water->render_data();
        const std::vector<DrawnTile> tiles = tiles_of(data);
        const std::vector<DrawnVertex> vertices = vertices_of(data);
        std::map<std::pair<long, long>, float> heights;
        for (std::size_t index = 0; index < tiles.size(); ++index)
        {
            const DrawnTile& tile = tiles[index];
            for (std::uint32_t place = 0; place < GRID * GRID; ++place)
            {
                const std::uint32_t x = place % GRID;
                const std::uint32_t z = place / GRID;
                if (x != 0 && z != 0 && x != WATER_TILE_CELLS && z != WATER_TILE_CELLS)
                {
                    continue;
                }
                const float at_x = tile.minimum.x + static_cast<float>(x) * tile.cell_size;
                const float at_z = tile.minimum.z + static_cast<float>(z) * tile.cell_size;
                const DrawnVertex& vertex = vertices[index * GRID * GRID + place];
                const auto [known, added] = heights.try_emplace({std::lround(at_x * 8.0F), std::lround(at_z * 8.0F)}, vertex.surface);
                if (!added)
                {
                    ++shared;
                    ASSERT_EQ(known->second, vertex.surface) << "at " << at_x << ", " << at_z << ", level " << tile.level;
                }

                // Beside a coarser tile, between two of its vertices: their mean.
                const bool odd = x % 2 != 0 || z % 2 != 0;
                const float beyond_x = at_x + (x == 0 ? -0.1F : (x == WATER_TILE_CELLS ? 0.1F : 0.0F));
                const float beyond_z = at_z + (z == 0 ? -0.1F : (z == WATER_TILE_CELLS ? 0.1F : 0.0F));
                const Found beyond = ground.at(beyond_x, beyond_z);
                if (odd && beyond.tile != nullptr && beyond.tile->level > tile.level)
                {
                    const std::size_t along = x % 2 != 0 ? 1 : 0;
                    ++hanging[along];
                    const std::uint32_t stride = along == 1 ? 1U : GRID;
                    const float mean = 0.5F * (vertices[index * GRID * GRID + place - stride].surface + vertices[index * GRID * GRID + place + stride].surface);
                    ASSERT_EQ(vertex.surface, mean) << "at " << at_x << ", " << at_z << ", level " << tile.level;
                    float own = 0.0F;
                    float wet = 0.0F;
                    for (const auto& [side_x, side_z] : {std::pair{-0.05F, -0.05F}, std::pair{0.05F, -0.05F}, std::pair{-0.05F, 0.05F}, std::pair{0.05F, 0.05F}})
                    {
                        const Found quarter = ground.at(at_x + side_x, at_z + side_z);
                        if (quarter.tile != nullptr && quarter.is_wet())
                        {
                            own += quarter.surface();
                            wet += 1.0F;
                        }
                    }
                    where_it_matters[along] += wet > 0.0F && std::abs(own / wet - mean) > 1e-5F ? 1U : 0U;
                }
            }
        }
    }
    EXPECT_GT(shared, 500U);
    for (const std::size_t along : {std::size_t{0}, std::size_t{1}})
    {
        EXPECT_GT(hanging[along], 30U) << along;
        EXPECT_GT(where_it_matters[along], 5U) << along;
    }
}

TEST_P(GpuXpbdWaterViewsTest, CurtainsHangWhereWaterFalls)
{
    // A weir across a channel, water 0.3 m over its crest and 0.2 m deep behind; another channel whose bed drops by 2 m, dry
    // ground behind. One curtain per cell of the edge, falling that way, from the water over it to the water under it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> weir =
        gpu::create_water(*simulated, {.domain = {.minimum_x = -16.0F, .minimum_z = 0.0F, .size_x = 32.0F, .size_z = 8.0F}, .coarsest_level = 0, .debug_name = "weir"});
    (void)weir->add_boundary({.kind = WaterBoundaryKind::WEIR, .first = {0.0F, 0.0F}, .second = {0.0F, 8.0F}, .level = 1.0F});
    weir->fill({.area = rectangle(-17.0F, -1.0F, 0.0F, 9.0F), .level = 1.3F});
    weir->fill({.area = rectangle(0.0F, -1.0F, 17.0F, 9.0F), .level = 0.2F});
    const std::unique_ptr<gpu::Water> cliff =
        gpu::create_water(*simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = 100.0F, .size_x = 8.0F, .size_z = 16.0F}, .coarsest_level = 0, .debug_name = "cliff"});
    gpu::Bathymetry bed{.minimum_x = -8.125F, .minimum_z = 99.875F, .spacing = 0.25F, .count_x = 36, .count_z = 68};
    for (std::uint32_t z = 0; z < bed.count_z; ++z)
    {
        bed.heights.insert(bed.heights.end(), bed.count_x, bed.minimum_z + static_cast<float>(z) * bed.spacing < 108.0F ? -1.0F : 1.0F);
    }
    cliff->set_bathymetry(bed);
    cliff->fill({.area = rectangle(-9.0F, 108.0F, 1.0F, 117.0F), .level = 1.5F});
    for (gpu::Water* water : {weir.get(), cliff.get()})
    {
        water->set_rendering(true);
    }
    run(*simulated, 6);
    for (const bool over_weir : {true, false})
    {
        SCOPED_TRACE(over_weir ? "over the weir" : "over the cliff");
        const gpu::Water& water = over_weir ? *weir : *cliff;
        const std::vector<DrawnCurtain> curtains = curtains_of(water.render_data());
        const std::vector<gpu::WaterTileContents> contents = water.read_tiles();
        const Ground ground{contents};
        ASSERT_EQ(curtains.size(), 32U);
        std::set<float> places;
        for (const DrawnCurtain& curtain : curtains)
        {
            places.insert(over_weir ? curtain.center.z : curtain.center.x);
            EXPECT_EQ(over_weir ? curtain.center.x : curtain.center.z, over_weir ? 0.0F : 108.0F);
            EXPECT_EQ(curtain.toward, (over_weir ? WaterPoint{.x = 1.0F} : WaterPoint{.z = -1.0F}));
            EXPECT_EQ(curtain.width, 0.25F);
            const Found above = ground.at(curtain.center.x - 0.1F * curtain.toward.x, curtain.center.z - 0.1F * curtain.toward.z);
            const Found below = ground.at(curtain.center.x + 0.1F * curtain.toward.x, curtain.center.z + 0.1F * curtain.toward.z);
            const float head = above.surface() - 1.0F;
            EXPECT_NEAR(curtain.depth, head * 2.0F / 3.0F, 1e-5F);
            EXPECT_NEAR(curtain.top, 1.0F + head * 2.0F / 3.0F, 1e-5F);
            EXPECT_NEAR(curtain.bottom, below.surface(), 1e-5F);
            EXPECT_GE(curtain.speed, std::sqrt(GRAVITY * head * 2.0F / 3.0F) * 0.999F);
            EXPECT_LT(curtain.speed, 6.0F);
            EXPECT_NEAR(curtain.gravity, GRAVITY, 1e-5F);
        }
        EXPECT_EQ(places.size(), curtains.size()) << "two curtains on one face";
    }
    // Still water makes none.
    weir->fill({.level = 0.5F});
    run(*simulated, 2);
    EXPECT_TRUE(curtains_of(weir->render_data()).empty());
}

TEST_P(GpuXpbdWaterViewsTest, PlacesAskedForFindTheWaterOfTheStep)
{
    // At the centers of cells: their own water. Elsewhere: between that of the cells around. Asked for on the CPU and through a
    // batch: the same. (A step of water in the pool sends waves over its coarser cells.)
    const Valley scene = valley();
    scene.water->fill({.area = rectangle(43.0F, -17.0F, 50.0F, 17.0F), .level = -0.25F});
    run(*scene.world, 30);
    std::vector<WaterPoint> points;
    std::mt19937 generator{5};
    std::uniform_real_distribution<float> along{-34.0F, 98.0F};
    std::uniform_real_distribution<float> across{-17.0F, 17.0F};
    for (int point = 0; point < 400; ++point)
    {
        points.push_back({.x = (std::floor(along(generator) * 4.0F) + 0.5F) * 0.25F, .z = (std::floor(across(generator) * 4.0F) + 0.5F) * 0.25F});
    }
    constexpr std::uint32_t CAPACITY = 500;
    const std::unique_ptr<gfx::Buffer> requests = m_device->create_buffer({.size = WATER_QUERY_HEADER_BYTES + CAPACITY * WATER_QUERY_REQUEST_BYTES + 32,
                                                                           .usage = gfx::BufferUsage::STORAGE,
                                                                           .location = gfx::MemoryLocation::HOST_UPLOAD,
                                                                           .sharing = gfx::SharingMode::CONCURRENT,
                                                                           .debug_name = "water requests"});
    const std::unique_ptr<gfx::Buffer> results = m_device->create_buffer({.size = CAPACITY * WATER_QUERY_RESULT_BYTES + 16,
                                                                          .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_SOURCE,
                                                                          .sharing = gfx::SharingMode::CONCURRENT,
                                                                          .debug_name = "water results"});
    const auto count = static_cast<std::uint32_t>(points.size());
    std::memcpy(requests->mapped_memory().data() + 32, &count, sizeof(count));
    for (std::size_t point = 0; point < points.size(); ++point)
    {
        std::memcpy(requests->mapped_memory().data() + 32 + WATER_QUERY_HEADER_BYTES + point * WATER_QUERY_REQUEST_BYTES, &points[point], sizeof(WaterPoint));
    }
    requests->flush_mapped_range();
    scene.water->set_query_batch({.requests = requests.get(), .requests_offset = 32, .results = results.get(), .results_offset = 16, .capacity = CAPACITY});
    const gpu::WaterSampleTicket ticket = scene.water->request_samples(points);
    const gpu::WaterSampleTicket none = scene.water->request_samples({});
    EXPECT_NE(ticket, none);
    EXPECT_FALSE(scene.water->samples(ticket).has_value()) << "before the step";
    run(*scene.world, 1);
    const std::optional<std::vector<gpu::WaterSample>> samples = scene.water->samples(ticket);
    ASSERT_TRUE(samples.has_value());
    ASSERT_EQ(samples->size(), points.size());
    EXPECT_FALSE(scene.water->samples(ticket).has_value()) << "given once";
    EXPECT_TRUE(scene.water->samples(none).has_value());
    const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
    const Ground ground{contents};
    const std::vector<std::array<std::uint32_t, 8>> batch =
        read_buffer<std::array<std::uint32_t, 8>>(*results, CAPACITY / 2, gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    std::uint32_t wet = 0;
    std::uint32_t outside = 0;
    std::uint32_t at_center = 0;
    std::uint32_t telling = 0;
    for (std::size_t index = 0; index < points.size(); ++index)
    {
        const gpu::WaterSample& sample = (*samples)[index];
        const Found cell = ground.at(points[index].x, points[index].z);
        ASSERT_EQ(sample.covered, cell.tile != nullptr) << "point " << index;
        if (index + 1 < batch.size())
        {
            // (The results start 16 bytes into their buffer: half a result.)
            std::array<std::uint32_t, 8> answer{};
            std::ranges::copy(batch[index] | std::views::drop(4), answer.begin());
            std::ranges::copy(batch[index + 1] | std::views::take(4), answer.begin() + 4);
            EXPECT_EQ(std::bit_cast<float>(answer[0]), sample.surface) << "point " << index;
            EXPECT_EQ(std::bit_cast<float>(answer[1]), sample.depth);
            EXPECT_EQ((answer[6] & 2U) != 0, sample.wet);
        }
        if (cell.tile == nullptr)
        {
            ++outside;
            EXPECT_FALSE(sample.wet);
            continue;
        }
        EXPECT_EQ(sample.level, cell.tile->level);
        EXPECT_EQ(sample.region, points[index].x < 8.0F ? 1U : 0U);
        EXPECT_EQ(sample.wet, cell.is_wet());
        EXPECT_EQ(sample.ground, cell.ground());
        if (!cell.is_wet())
        {
            EXPECT_EQ(sample.depth, 0.0F);
            EXPECT_EQ(sample.surface, cell.ground());
            continue;
        }
        ++wet;
        if (cell.tile->level == 0)
        {
            // The very center of its cell.
            ++at_center;
            EXPECT_EQ(sample.surface, cell.surface()) << "point " << index;
            EXPECT_EQ(sample.depth, cell.depth());
            EXPECT_NEAR(sample.velocity.x, cell.velocity().x, 1e-5F + 1e-5F * std::abs(cell.velocity().x));
            EXPECT_NEAR(sample.velocity.z, cell.velocity().z, 1e-5F + 1e-5F * std::abs(cell.velocity().z));
        }
        else
        {
            // Between cells: within what those around hold.
            float lowest = cell.surface();
            float highest = cell.surface();
            for (int near = 0; near < 9; ++near)
            {
                const Found other = ground.at(cell.center_x + static_cast<float>(near % 3 - 1) * cell.tile->cell_size, cell.center_z + static_cast<float>(near / 3 - 1) * cell.tile->cell_size);
                if (other.is_wet())
                {
                    lowest = std::min(lowest, other.surface());
                    highest = std::max(highest, other.surface());
                }
            }
            EXPECT_GE(sample.surface, lowest - 1e-5F);
            EXPECT_LE(sample.surface, highest + 1e-5F);

            // Among four wet cells of its level: where it lies between them.
            const float size = cell.tile->cell_size;
            const float low_x = cell.center_x - (points[index].x < cell.center_x ? size : 0.0F);
            const float low_z = cell.center_z - (points[index].z < cell.center_z ? size : 0.0F);
            const std::array<Found, 4> corners{ground.at(low_x, low_z), ground.at(low_x + size, low_z), ground.at(low_x, low_z + size), ground.at(low_x + size, low_z + size)};
            if (std::ranges::all_of(corners, [&](const Found& corner) { return corner.tile != nullptr && corner.tile->level == cell.tile->level && corner.is_wet(); }))
            {
                const float part_x = (points[index].x - low_x) / size;
                const float part_z = (points[index].z - low_z) / size;
                const auto between = [&](const auto& value) {
                    return std::lerp(std::lerp(value(corners[0]), value(corners[1]), part_x), std::lerp(value(corners[2]), value(corners[3]), part_x), part_z);
                };
                const float surface = between([](const Found& corner) { return corner.surface(); });
                EXPECT_NEAR(sample.surface, surface, 1e-5F) << "point " << index;
                EXPECT_NEAR(sample.depth, between([](const Found& corner) { return corner.depth(); }), 1e-5F) << "point " << index;
                telling += std::abs(surface - cell.surface()) > 1e-4F ? 1U : 0U;
            }
        }
    }
    EXPECT_GT(wet, 100U);
    EXPECT_GT(outside, 10U);
    EXPECT_GT(at_center, 30U);
    EXPECT_GT(telling, 10U) << "places between cells whose water differs";

    // What cannot be.
    EXPECT_THROW(scene.water->set_query_batch({.capacity = 4}), PhysicsError);
    EXPECT_THROW(scene.water->set_query_batch({.requests = requests.get(), .requests_offset = 8, .results = results.get(), .capacity = 4}), PhysicsError);
    EXPECT_THROW(scene.water->set_query_batch({.requests = requests.get(), .results = results.get(), .capacity = CAPACITY + 10}), PhysicsError);
    const std::vector<WaterPoint> too_many(WATER_MAXIMUM_QUERIES + 1);
    EXPECT_THROW((void)scene.water->request_samples(too_many), PhysicsError);
    scene.water->set_query_batch({});
    run(*scene.world, 1);
}

TEST_P(GpuXpbdWaterViewsTest, EachHeatmapShowsWhatItNames)
{
    const Valley scene = valley();
    scene.water->set_debug_enabled(true);
    run(*scene.world, 40);
    EXPECT_EQ(scene.water->debug_data().heatmap, WaterDebugView::NONE);
    EXPECT_EQ(scene.water->render_data().step, 0U) << "no tiles are drawn for nothing";
    std::map<WaterDebugView, std::uint32_t> telling; // cells that are not what most are
    for (const WaterDebugView view : HEATMAPS)
    {
        SCOPED_TRACE(gfx::to_string(view));
        scene.water->set_debug_view(every_view(), false);
        scene.water->set_debug_view(view, true);
        run(*scene.world, 1);
        const gpu::WaterDebugData data = scene.water->debug_data();
        const gpu::WaterRenderData drawn = scene.water->render_data();
        ASSERT_EQ(data.heatmap, view);
        ASSERT_EQ(data.views, view);
        ASSERT_EQ(drawn.step, data.step);
        const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
        const Ground ground{contents};
        const gpu::WaterStatistics statistics = scene.water->statistics();
        const std::vector<float> heat = shown<float>(data.heat, std::size_t{drawn.tile_count} * WATER_TILE_CELLS * WATER_TILE_CELLS);
        ASSERT_EQ(drawn.tile_count, contents.size());
        ASSERT_LT(data.heat_minimum, data.heat_maximum);
        for (std::size_t tile = 0; tile < contents.size(); ++tile)
        {
            for (std::size_t index = 0; index < contents[tile].depths.size(); ++index)
            {
                if (index % WATER_TILE_CELLS >= contents[tile].cells_x || index / WATER_TILE_CELLS >= contents[tile].cells_z)
                {
                    continue;
                }
                const Found cell{.tile = &contents[tile], .cell = index};
                const float value = heat[tile * WATER_TILE_CELLS * WATER_TILE_CELLS + index];
                const WaterPoint velocity = cell.velocity();
                const float speed = std::hypot(velocity.x, velocity.z);
                const float waves = std::sqrt(GRAVITY * cell.depth());
                const bool raised = cell.ground() > contents[tile].beds[index];
                std::optional<float> expected;
                float tolerance = 1e-5F;
                switch (view)
                {
                    case WaterDebugView::LOD_LEVELS:
                        expected = static_cast<float>(contents[tile].level);
                        telling[view] += contents[tile].level > 0 ? 1U : 0U;
                        break;
                    case WaterDebugView::OBSTACLE_FLAGS:
                    {
                        const WaterCellClass kind = cell.open() < 1.0F ? WaterCellClass::NARROWED
                                                    : raised           ? (cell.is_wet() ? WaterCellClass::SUBMERGED : WaterCellClass::PIERCED)
                                                                       : (cell.is_wet() ? WaterCellClass::WET : WaterCellClass::DRY);
                        expected = static_cast<float>(std::to_underlying(kind));
                        telling[view] += kind == WaterCellClass::SUBMERGED || kind == WaterCellClass::PIERCED ? 1U : 0U;
                        break;
                    }
                    case WaterDebugView::POROSITY:
                        expected = cell.open();
                        telling[view] += cell.open() < 1.0F ? 1U : 0U;
                        break;
                    case WaterDebugView::FORM_DRAG:
                        EXPECT_GE(value, 0.0F);
                        EXPECT_TRUE(cell.open() < 1.0F || value == 0.0F);
                        telling[view] += value > 1e-3F ? 1U : 0U;
                        break;
                    case WaterDebugView::HEIGHT:
                        expected = cell.depth();
                        telling[view] += cell.depth() > 0.1F ? 1U : 0U;
                        break;
                    case WaterDebugView::SURFACE:
                        expected = cell.surface();
                        telling[view] += 1U;
                        break;
                    case WaterDebugView::FROUDE:
                        expected = cell.is_wet() && waves > 0.0F ? speed / waves : 0.0F;
                        tolerance = 1e-4F + 1e-4F * *expected;
                        telling[view] += value > 1.0F ? 1U : 0U;
                        break;
                    case WaterDebugView::WET_DRY:
                        expected = cell.is_wet() ? 1.0F : (cell.depth() > WATER_DEFAULT_DRY_DEPTH ? 0.5F : 0.0F);
                        telling[view] += value > 0.0F ? 1U : 0U;
                        break;
                    case WaterDebugView::CFL:
                        expected = (std::abs(velocity.x) + std::abs(velocity.z) + 2.0F * waves) * statistics.update_seconds / contents[tile].cell_size;
                        tolerance = 1e-4F;
                        EXPECT_LE(value, WATER_MAXIMUM_CFL);
                        telling[view] += value > 0.1F ? 1U : 0U;
                        break;
                    case WaterDebugView::BODY_SOURCES:
                        expected = cell.displaced();
                        telling[view] += value > 0.0F ? 1U : 0U;
                        break;
                    case WaterDebugView::WELL_BALANCED_RESIDUAL:
                        EXPECT_GE(value, 0.0F);
                        telling[view] += 1U;
                        break;
                    case WaterDebugView::RIPPLES:
                    {
                        // What runs in through the cell's edges and not out of them.
                        const float size = contents[tile].cell_size;
                        const Found here = ground.at(contents[tile].minimum_x + (static_cast<float>(index % WATER_TILE_CELLS) + 0.5F) * size,
                                                     contents[tile].minimum_z + (static_cast<float>(index / WATER_TILE_CELLS) + 0.5F) * size);
                        const auto through = [&](float aside_x, float aside_z) {
                            const Found beyond = ground.at(here.center_x + aside_x * size, here.center_z + aside_z * size);
                            const auto momentum = [aside_x](const Found& of) { return aside_x != 0.0F ? of.tile->momenta_x[of.cell] : of.tile->momenta_z[of.cell]; };
                            return beyond.is_wet() ? 0.5F * (momentum(here) + momentum(beyond)) : 0.0F;
                        };
                        expected = cell.is_wet() ? (through(-1.0F, 0.0F) - through(1.0F, 0.0F) + through(0.0F, -1.0F) - through(0.0F, 1.0F)) / size : 0.0F;
                        tolerance = 2e-4F + 1e-4F * std::abs(*expected);
                        telling[view] += std::abs(value) > 1e-3F ? 1U : 0U;
                        break;
                    }
                    default:
                        expected = 0.0F; // no cell is not a number
                        telling[view] += 1U;
                        break;
                }
                if (expected.has_value())
                {
                    ASSERT_NEAR(value, *expected, tolerance) << "tile " << tile << ", cell " << index % WATER_TILE_CELLS << ", " << index / WATER_TILE_CELLS;
                }
                if (cell.is_wet() && view != WaterDebugView::RIPPLES) // (its range ends where a waterfall's would hide the rest)
                {
                    EXPECT_GE(value, data.heat_minimum - 1e-5F);
                    EXPECT_LE(value, data.heat_maximum + 1e-5F);
                }
            }
        }
    }
    for (const WaterDebugView view : HEATMAPS)
    {
        EXPECT_GT(telling[view], 0U) << gfx::to_string(view) << " had nothing to show";
    }

    // Two at once: the first of the enumeration.
    scene.water->set_debug_view(WaterDebugView::HEIGHT | WaterDebugView::CFL | WaterDebugView::POROSITY, true);
    run(*scene.world, 1);
    EXPECT_EQ(scene.water->debug_data().heatmap, WaterDebugView::POROSITY);
}

TEST_P(GpuXpbdWaterViewsTest, LinesShowTheWaterAndWhatItMeets)
{
    const Valley scene = valley();
    scene.water->set_debug_enabled(true);
    run(*scene.world, 40);
    // Those of the CPU: each alone draws something here, and all of them are gone without it. (Tiles split where water is
    // poured into the far pool.)
    for (const WaterDebugView view : CPU_LINES)
    {
        SCOPED_TRACE(gfx::to_string(view));
        scene.water->set_debug_view(every_view(), false);
        scene.water->set_debug_view(view, true);
        std::size_t most = 0;
        for (int step = 0; step < 6; ++step)
        {
            if (step == 3)
            {
                scene.water->fill({.area = rectangle(78.0F, -2.0F, 82.0F, 2.0F), .level = 0.5F});
            }
            run(*scene.world, 1);
            most = std::max(most, scene.water->debug_lines().line_count());
        }
        EXPECT_GT(most, 0U);
        EXPECT_EQ(scene.water->render_data().step, 0U) << "lines alone draw no surface";
    }

    // The arrows: along the water's velocity, over its surface.
    scene.water->set_debug_view(every_view(), false);
    scene.water->set_debug_view(WaterDebugView::VELOCITY | WaterDebugView::LEVEL_SEAM_FLUX, true);
    run(*scene.world, 1);
    const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
    const Ground ground{contents};
    const gpu::WaterDebugData data = scene.water->debug_data();
    const std::size_t arrow_vertices = contents.size() * 64 * 6;
    ASSERT_GT(data.line_vertices, arrow_vertices) << "no seam";
    EXPECT_EQ((data.line_vertices - arrow_vertices) % WATER_TILE_CELLS, 0U);
    const std::vector<LineVertex> lines = shown<LineVertex>(data.lines, data.line_vertices);
    std::uint32_t arrows = 0;
    for (std::size_t first = 0; first < arrow_vertices; first += 6)
    {
        const Vector3 from = lines[first].position;
        const Vector3 way = lines[first + 1].position - from;
        if (lines[first].color == 0)
        {
            continue;
        }
        const Found cell = ground.at(from.x + 0.01F, from.z + 0.01F);
        ASSERT_NE(cell.tile, nullptr);
        const WaterPoint velocity = cell.velocity();
        const float speed = std::hypot(velocity.x, velocity.z);
        if (speed > 0.5F && cell.depth() > 0.5F)
        {
            ++arrows;
            EXPECT_GT((way.x * velocity.x + way.z * velocity.z) / (speed * std::hypot(way.x, way.z)), 0.8F) << "at " << from.x << ", " << from.z;
            EXPECT_NEAR(from.y, cell.surface(), 0.3F);
        }
    }
    EXPECT_GT(arrows, 20U);

    // The seams: water passes them, as much on both sides.
    EXPECT_EQ(data.seam_imbalance, 0.0F);
    std::uint32_t passing = 0;
    for (std::size_t first = arrow_vertices; first < data.line_vertices; first += 2)
    {
        const Vector3 way = lines[first + 1].position - lines[first].position;
        passing += gfx::length(way) > 0.01F ? 1U : 0U;
        EXPECT_EQ(lines[first].color, lines[arrow_vertices].color) << "a seam is red";
    }
    EXPECT_GT(passing, 10U);
}

TEST_P(GpuXpbdWaterViewsTest, ALakeAtRestHasNoResidual)
{
    // A lake over an uneven bed around islands, tiles of three levels: not a bit of its depth changes.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water =
        gpu::create_water(*simulated, {.domain = {.minimum_x = -32.0F, .minimum_z = -32.0F, .size_x = 64.0F, .size_z = 64.0F}, .coarsest_level = 3, .still_speed = 0.0F, .debug_name = "rest"});
    gpu::Bathymetry bed{.minimum_x = -33.0F, .minimum_z = -33.0F, .spacing = 1.0F, .count_x = 67, .count_z = 67};
    for (std::uint32_t point = 0; point < bed.count_x * bed.count_z; ++point)
    {
        bed.heights.push_back(-1.5F + 1.9F * std::sin(0.21F * static_cast<float>(point % bed.count_x)) * std::cos(0.17F * static_cast<float>(point / bed.count_x)));
    }
    water->set_bathymetry(bed);
    water->fill({.level = 0.0F});
    water->set_debug_enabled(true);
    water->set_debug_view(WaterDebugView::WELL_BALANCED_RESIDUAL | WaterDebugView::LEVEL_SEAM_FLUX, true);
    float residual = 0.0F;
    float imbalance = 0.0F;
    for (int step = 0; step < 30; ++step)
    {
        run(*simulated, 1);
        residual = std::max(residual, water->debug_data().rest_residual);
        imbalance = std::max(imbalance, water->debug_data().seam_imbalance);
    }
    EXPECT_EQ(water->debug_data().heatmap, WaterDebugView::WELL_BALANCED_RESIDUAL);
    EXPECT_GT(water->debug_data().line_vertices, 0U) << "no seam";
    EXPECT_EQ(residual, 0.0F);
    EXPECT_EQ(imbalance, 0.0F);
}

TEST_P(GpuXpbdWaterViewsTest, NothingPassesBetweenStillWaterAndTheRest)
{
    // Tiles of four levels around a post in a lake, some still when a ball falls into the far corner and wakes the others:
    // what leaves the tiles of one level enters those of the next, and nothing a tile that is still; gray lines go around it.
    Valley scene;
    scene.world = world();
    scene.water = gpu::create_water(*scene.world, {.domain = {.minimum_x = -32.0F, .minimum_z = -32.0F, .size_x = 64.0F, .size_z = 56.0F},
                                                   .coarsest_level = 3,
                                                   .bed = -2.0F,
                                                   .debug_name = "quiet"});
    scene.put(make_shape(CylinderShape{.half_height = 3.0F, .radius = 0.6F}), {.kind = BodyKind::STATIC, .pose = {.position = {20.0F, 0.0F, 14.0F}}});
    scene.water->fill({.level = 0.0F});
    scene.water->set_debug_enabled(true);
    scene.water->set_debug_view(WaterDebugView::LEVEL_SEAM_FLUX | WaterDebugView::TILE_ACTIVITY | WaterDebugView::WELL_BALANCED_RESIDUAL, true);
    run(*scene.world, 120);
    EXPECT_EQ(scene.water->statistics().still_tiles, scene.water->statistics().active_tiles);
    EXPECT_EQ(scene.water->debug_data().seam_imbalance, 0.0F);
    EXPECT_EQ(scene.water->debug_data().rest_residual, 0.0F);
    EXPECT_EQ(scene.water->debug_lines().line_count(), 4U * scene.water->statistics().active_tiles);
    const double volume = scene.water->statistics().volume;
    EXPECT_NEAR(volume, 2.0 * 64.0 * 56.0, 6.0);

    scene.put(make_shape(SphereShape{.radius = 0.5F}), {.pose = {.position = {-26.0F, 1.0F, -26.0F}}}, 600.0F);
    int both = 0;
    for (int step = 0; step < 240; ++step)
    {
        run(*scene.world, 1);
        const gpu::WaterStatistics now = scene.water->statistics();
        both += now.still_tiles > 0 && now.still_tiles < now.active_tiles ? 1 : 0;
        ASSERT_EQ(scene.water->debug_data().seam_imbalance, 0.0F) << "step " << step << ", " << now.still_tiles << " still";
        ASSERT_NEAR(now.volume, volume, 1e-6 * volume) << "step " << step;
    }
    EXPECT_GT(both, 60);
}

TEST_P(GpuXpbdWaterViewsTest, RipplesSpreadFromWhatFallsIn)
{
    // Calm water shows nothing; a ball that falls into it stands in a box, and its waves go as far as waves do.
    Valley scene;
    scene.world = world();
    scene.water = gpu::create_water(*scene.world, {.domain = {.minimum_x = -32.0F, .minimum_z = -32.0F, .size_x = 64.0F, .size_z = 64.0F},
                                                   .coarsest_level = 0,
                                                   .bed = -2.0F,
                                                   .debug_name = "pond"});
    scene.water->fill({.level = 0.0F});
    scene.water->set_debug_enabled(true);
    scene.water->set_debug_view(WaterDebugView::RIPPLES, true);
    run(*scene.world, 5);
    const auto heat_at = [&](auto&& visit) {
        const gpu::WaterDebugData data = scene.water->debug_data();
        EXPECT_EQ(data.heatmap, WaterDebugView::RIPPLES);
        EXPECT_EQ(data.heat_minimum, -data.heat_maximum);
        const std::vector<gpu::WaterTileContents> contents = scene.water->read_tiles();
        const std::vector<float> heat = shown<float>(data.heat, contents.size() * WATER_TILE_CELLS * WATER_TILE_CELLS);
        for (std::size_t index = 0; index < heat.size(); ++index)
        {
            const gpu::WaterTileContents& tile = contents[index / (std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS)];
            const std::size_t cell = index % (std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS);
            visit(tile.minimum_x + (static_cast<float>(cell % WATER_TILE_CELLS) + 0.5F) * tile.cell_size, tile.minimum_z + (static_cast<float>(cell / WATER_TILE_CELLS) + 0.5F) * tile.cell_size, heat[index]);
        }
    };
    heat_at([](float, float, float value) { ASSERT_EQ(value, 0.0F); });
    EXPECT_FLOAT_EQ(scene.water->debug_data().heat_maximum, 0.1F * WATER_RIPPLE_SPEED);
    EXPECT_EQ(scene.water->debug_lines().line_count(), 0U);

    scene.put(make_shape(SphereShape{.radius = 0.5F}), {.pose = {.position = {.y = 0.6F}}}, 2500.0F);
    int steps = 0;
    while (scene.water->bodies().empty() && steps++ < 60)
    {
        run(*scene.world, 1);
    }
    ASSERT_FALSE(scene.water->bodies().empty());
    constexpr int SPREADING = 120;
    for (int step = 0; step < SPREADING; ++step)
    {
        run(*scene.world, 1);
        if (step == 10)
        {
            // Sinking: its box and the arrow of its way down.
            const DebugLines lines = scene.water->debug_lines();
            EXPECT_EQ(lines.line_count(), 12U + 5U);
            const float height = scene.bodies.front()->state().pose.position.y;
            for (const DebugLineVertex& vertex : lines.vertices().first(24))
            {
                EXPECT_NEAR(std::abs(vertex.position.x), 0.53F, 0.01F);
                EXPECT_NEAR(std::abs(vertex.position.z), 0.53F, 0.01F);
                EXPECT_NEAR(std::abs(vertex.position.y - height), 0.53F, 0.02F) << "where it is after the step";
            }
        }
    }
    const float reach = std::sqrt(GRAVITY * 2.0F) * static_cast<float>(SPREADING) * STEP; // 8.9 m
    float farthest = 0.0F;
    float beyond = 0.0F;
    float lowest = 0.0F;
    float highest = 0.0F;
    heat_at([&](float x, float z, float value) {
        const float distance = std::hypot(x, z);
        farthest = std::abs(value) > 2e-3F ? std::max(farthest, distance) : farthest;
        beyond = distance > reach + 3.0F ? std::max(beyond, std::abs(value)) : beyond;
        lowest = std::min(lowest, value);
        highest = std::max(highest, value);
    });
    EXPECT_GT(farthest, 0.8F * reach);
    EXPECT_LT(farthest, reach + 2.5F) << "from the ball's rim, over the cells a wave's front is spread";
    EXPECT_LT(beyond, 1e-3F);
    EXPECT_GT(highest, 5e-3F) << "the surface rises before the wave's crest";
    EXPECT_LT(lowest, -5e-3F) << "and falls behind it";
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuXpbdWaterViewsTest, WhatIsOffRecordsNothing)
{
    if (!gfx::profiler::PROFILER_ENABLED)
    {
        GTEST_SKIP() << "the profiler is compiled out in this build (GFX_PROFILER off)";
    }
    const Valley scene = valley();
    run(*scene.world, 2);
    const auto passes = [&scene] {
        const std::unique_ptr<gfx::profiler::Profiler> recorder = gfx::profiler::create_profiler();
        gfx::profiler::set_current_profiler(recorder.get());
        const gfx::profiler::SessionHandle session = recorder->create_session({.name = "views"});
        for (int step = 0; step < 3; ++step)
        {
            recorder->begin_frame(session);
            scene.world->step(STEP);
            (void)recorder->end_frame(session);
        }
        const gfx::profiler::Trace trace = recorder->finalize_session(session);
        gfx::profiler::set_current_profiler(nullptr);
        std::set<std::string> names;
        for (const gfx::profiler::TraceFrame& frame : trace.frames())
        {
            for (const gfx::profiler::TraceGpuScope& scope : frame.gpu_scopes)
            {
                names.emplace(trace.sites()[scope.site].name);
            }
        }
        std::erase_if(names, [](const std::string& name) {
            return !name.starts_with("water_render") && !name.starts_with("water_debug") && !name.starts_with("water_query") && name != "water_seams (check)";
        });
        return names;
    };
    // Every view asked for, the master switch off.
    scene.water->set_debug_view(every_view(), true);
    EXPECT_EQ(scene.water->debug_views(), every_view());
    EXPECT_EQ(passes(), std::set<std::string>{});
    EXPECT_EQ(scene.water->debug_data().step, 0U);
    EXPECT_EQ(scene.water->debug_lines().line_count(), 0U);
    EXPECT_EQ(scene.water->render_data().step, 0U);

    // On: the passes of what is shown, and no others.
    scene.water->set_debug_enabled(true);
    EXPECT_EQ(passes(), (std::set<std::string>{"water_debug (arrows)", "water_debug (heatmap)", "water_render", "water_seams (check)"}));
    scene.water->set_debug_view(every_view(), false);
    scene.water->set_debug_view(WaterDebugView::QUADTREE | WaterDebugView::MASS_CONSERVATION, true);
    EXPECT_EQ(passes(), std::set<std::string>{});
    EXPECT_GT(scene.water->debug_lines().line_count(), 0U);
    scene.water->set_debug_enabled(false);
    scene.water->set_rendering(true);
    EXPECT_EQ(passes(), (std::set<std::string>{"water_render", "water_render (curtains)"}));
}

TEST_P(GpuXpbdWaterViewsTest, NothingShownChangesTheSimulation)
{
    // The same valley twice: nothing shown, or everything: the surface, every line, each heatmap in turn, places asked for on
    // the CPU and through a batch. The cells, the bodies: the same bits.
    std::array<std::vector<gpu::WaterTileContents>, 2> tiles;
    std::array<std::vector<gpu::WaterBodyState>, 2> loads;
    std::array<std::vector<RigidBodyState>, 2> bodies;
    std::array<gpu::WaterStatistics, 2> statistics;
    const std::unique_ptr<gfx::Buffer> requests = m_device->create_buffer(
        {.size = 1024, .usage = gfx::BufferUsage::STORAGE, .location = gfx::MemoryLocation::HOST_UPLOAD, .sharing = gfx::SharingMode::CONCURRENT, .debug_name = "water requests"});
    const std::unique_ptr<gfx::Buffer> results =
        m_device->create_buffer({.size = 1024, .usage = gfx::BufferUsage::STORAGE, .sharing = gfx::SharingMode::CONCURRENT, .debug_name = "water results"});
    std::ranges::fill(requests->mapped_memory(), std::byte{0});
    const std::uint32_t count = 8;
    std::memcpy(requests->mapped_memory().data(), &count, sizeof(count));
    requests->flush_mapped_range();
    for (const std::size_t shows : {0UZ, 1UZ})
    {
        const Valley scene = valley();
        if (shows == 1)
        {
            scene.water->set_rendering(true);
            scene.water->set_debug_enabled(true);
            scene.water->set_query_batch({.requests = requests.get(), .results = results.get(), .capacity = 32});
        }
        for (std::size_t step = 0; step < 90; ++step)
        {
            if (shows == 1)
            {
                scene.water->set_debug_view(every_view(), true);
                for (const WaterDebugView view : HEATMAPS | std::views::take(step % HEATMAPS.size()))
                {
                    scene.water->set_debug_view(view, false);
                }
                const std::array points{WaterPoint{.x = -10.0F + 0.1F * static_cast<float>(step), .z = 1.0F}, WaterPoint{.x = 100.0F}};
                (void)scene.water->request_samples(points);
            }
            if (step == 30)
            {
                scene.water->fill({.area = rectangle(78.0F, -2.0F, 82.0F, 2.0F), .level = 0.5F});
            }
            run(*scene.world, 1);
        }
        tiles[shows] = scene.water->read_tiles();
        loads[shows] = scene.water->bodies();
        statistics[shows] = scene.water->statistics();
        for (const std::unique_ptr<RigidBody>& body : scene.bodies)
        {
            bodies[shows].push_back(body->state());
        }
        EXPECT_EQ(scene.water->render_data().step, shows == 1 ? 90U : 0U);
    }
    ASSERT_EQ(tiles[0].size(), tiles[1].size());
    EXPECT_TRUE(tiles[0] == tiles[1]) << "the cells differ";
    EXPECT_EQ(loads[0].size(), 2U);
    EXPECT_EQ(std::ranges::count_if(std::views::zip(loads[0], loads[1]), [](const auto& pair) { return std::get<0>(pair).force != std::get<1>(pair).force; }), 0);
    EXPECT_EQ(statistics[0].volume, statistics[1].volume);
    for (std::size_t body = 0; body < bodies[0].size(); ++body)
    {
        EXPECT_EQ(bodies[0][body].pose.position, bodies[1][body].pose.position) << "body " << body;
        EXPECT_EQ(bodies[0][body].pose.orientation, bodies[1][body].pose.orientation) << "body " << body;
        EXPECT_EQ(bodies[0][body].linear_velocity, bodies[1][body].linear_velocity) << "body " << body;
    }
}

TEST_P(GpuXpbdWaterViewsTest, ShadersReadItAllThroughTheInclude)
{
    const Valley scene = valley();
    scene.water->set_rendering(true);
    scene.water->set_debug_enabled(true);
    scene.water->set_debug_view(WaterDebugView::HEIGHT | WaterDebugView::VELOCITY, true);
    run(*scene.world, 30);
    const gpu::WaterRenderData data = scene.water->render_data();
    const gpu::WaterDebugData debug = scene.water->debug_data();
    const std::vector<DrawnTile> tiles = tiles_of(data);
    const std::vector<DrawnVertex> vertices = vertices_of(data);
    const std::vector<DrawnCurtain> curtains = curtains_of(data);
    const std::vector<float> heat = shown<float>(debug.heat, tiles.size() * WATER_TILE_CELLS * WATER_TILE_CELLS);
    const std::vector<LineVertex> lines = shown<LineVertex>(debug.lines, debug.line_vertices);
    ASSERT_FALSE(curtains.empty()) << "water falls over the cliff";

    // What the include finds of a tile's vertices and cells, of the first lines and of a curtain.
    constexpr std::uint32_t COUNT = 1024;
    constexpr std::size_t WORDS = 24;
    const auto tile = static_cast<std::uint32_t>(tiles.size() / 2);
    const std::unique_ptr<gfx::Buffer> results = m_device->create_buffer(
        {.size = COUNT * WORDS * sizeof(float), .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_SOURCE, .debug_name = "water probe results"});
    const std::unique_ptr<gfx::ShaderModule> module = m_device->create_shader_module(gfx::tests::water_shaders::water_probe_comp);
    const std::unique_ptr<gfx::ComputePipeline> pipeline = m_device->create_compute_pipeline({.shader = module->handle(), .debug_name = "water probe"});
    VulkanDeviceTest::run([&](gfx::GraphicsRecorder& recorder) {
        recorder.bind_pipeline(pipeline->handle());
        recorder.push_constants(ProbePush{.tiles = data.tiles.index,
                                          .vertices = data.vertices.index,
                                          .curtains = data.curtains.index,
                                          .heat = debug.heat.index,
                                          .lines = debug.lines.index,
                                          .results = results->bindless_index().value(),
                                          .tile = tile,
                                          .count = COUNT});
        recorder.dispatch(COUNT / 64);
    });
    const std::vector<float> found = read_buffer<float>(*results, COUNT * WORDS, gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    for (std::uint32_t index = 0; index < COUNT; ++index)
    {
        const std::span<const float> probe = std::span{found}.subspan(index * WORDS, WORDS);
        const DrawnVertex& vertex = vertices[std::size_t{tile} * GRID * GRID + index];
        const auto expect = [&](std::size_t word, float expected, float tolerance) { ASSERT_NEAR(probe[word], expected, tolerance) << "probe " << index << ", word " << word; };
        expect(0, tiles[tile].minimum.x + static_cast<float>(index % GRID) * tiles[tile].cell_size, 1e-5F);
        expect(1, vertex.surface, 0.0F);
        expect(2, tiles[tile].minimum.z + static_cast<float>(index / GRID) * tiles[tile].cell_size, 1e-5F);
        const std::array<float, 2> slope = DrawnVertex::halves(vertex.slope);
        const float steep = std::sqrt(1.0F + slope[0] * slope[0] + slope[1] * slope[1]);
        expect(3, -slope[0] / steep, 1e-5F);
        expect(4, 1.0F / steep, 1e-5F);
        expect(5, -slope[1] / steep, 1e-5F);
        expect(6, DrawnVertex::halves(vertex.velocity)[0], 1e-5F);
        expect(7, DrawnVertex::halves(vertex.velocity)[1], 1e-5F);
        expect(8, vertex.depth(), 1e-5F);
        expect(9, DrawnVertex::halves(vertex.deep)[1], 1e-5F);
        expect(10, vertex.shore(), 1e-5F);
        expect(11, vertex.wet(), 1e-5F);
        expect(12, heat[std::size_t{tile} * WATER_TILE_CELLS * WATER_TILE_CELLS + index], 0.0F);
        const LineVertex& line = lines[index];
        expect(13, line.position.x, 0.0F);
        expect(14, line.position.y, 0.0F);
        expect(15, line.position.z, 0.0F);
        expect(16, static_cast<float>(line.color & 0xFFU) / 255.0F, 1e-5F);

        // The first curtain's sheet: from the edge down to the water below, thrown forward.
        const DrawnCurtain& curtain = curtains.front();
        const std::uint32_t corner = index % (6 * WATER_CURTAIN_SEGMENTS);
        const std::uint32_t row = corner / 6 + (corner % 6 == 2 || corner % 6 == 3 || corner % 6 == 5 ? 1U : 0U);
        const float seconds = static_cast<float>(row) / static_cast<float>(WATER_CURTAIN_SEGMENTS) * std::sqrt(2.0F * (curtain.top - curtain.bottom) / curtain.gravity);
        expect(18, curtain.top - 0.5F * curtain.gravity * seconds * seconds, 1e-3F);
        const float thrown = (probe[17] - curtain.center.x) * curtain.toward.x + (probe[19] - curtain.center.z) * curtain.toward.z;
        ASSERT_NEAR(thrown, curtain.speed * seconds, 1e-3F);
        const float aside = (probe[17] - curtain.center.x) * -curtain.toward.z + (probe[19] - curtain.center.z) * curtain.toward.x;
        ASSERT_NEAR(std::abs(aside), 0.5F * curtain.width, 1e-3F);
        expect(21, static_cast<float>(row) / static_cast<float>(WATER_CURTAIN_SEGMENTS), 1e-5F);
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterViewsTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });

TEST(GpuXpbdWaterIncludeTest, TheIncludeDefinesTheLibrarysConstants)
{
    std::ifstream file{GFX_TEST_WATER_GLSL};
    ASSERT_TRUE(file.is_open());
    std::map<std::string, std::uint32_t> defined;
    for (std::string line; std::getline(file, line);)
    {
        std::istringstream words{line};
        std::string directive;
        std::string name;
        std::uint32_t value = 0;
        if (words >> directive >> name >> value && directive == "#define")
        {
            defined.emplace(name, value);
        }
    }
    const std::map<std::string, std::uint32_t> expected{{"GFX_WATER_TILE_CELLS", WATER_TILE_CELLS},
                                                        {"GFX_WATER_TILE_VERTICES", WATER_TILE_CELLS + 1},
                                                        {"GFX_WATER_TILE_WORDS", WATER_RENDER_TILE_WORDS},
                                                        {"GFX_WATER_VERTEX_WORDS", WATER_VERTEX_WORDS},
                                                        {"GFX_WATER_CURTAIN_WORDS", WATER_CURTAIN_WORDS},
                                                        {"GFX_WATER_CURTAIN_SEGMENTS", WATER_CURTAIN_SEGMENTS},
                                                        {"GFX_WATER_LINE_WORDS", WATER_LINE_WORDS}};
    EXPECT_EQ(defined, expected);
}

TEST(GpuXpbdWaterIncludeTest, TheGridsTrianglesFaceUpAndCoverTheTile)
{
    static constexpr auto INDICES = gpu::water_grid_indices();
    double covered = 0.0;
    for (std::size_t triangle = 0; triangle < INDICES.size(); triangle += 3)
    {
        const auto corner = [&](std::size_t index) {
            return Vector3{static_cast<float>(INDICES[triangle + index] % GRID), 0.0F, static_cast<float>(INDICES[triangle + index] / GRID)};
        };
        const Vector3 normal = gfx::cross(corner(1) - corner(0), corner(2) - corner(0));
        ASSERT_GT(normal.y, 0.0F) << "triangle " << triangle / 3;
        covered += 0.5 * static_cast<double>(normal.y);
    }
    EXPECT_EQ(covered, static_cast<double>(WATER_TILE_CELLS * WATER_TILE_CELLS));
}

} // namespace
