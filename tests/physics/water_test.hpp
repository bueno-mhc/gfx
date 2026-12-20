// What the tests of the GPU backend's water share: a world on each GPU with the validation layers, channels and their dams,
// the cells read back, Ritter's and Stoker's solutions of a dam break.
#pragma once

#include "vulkan_test.hpp"

import gfx.physics;
import gfx.physics.gpu_xpbd;

namespace gfx::tests::water
{

using namespace gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;
using gpu::WaterPoint;

inline constexpr float STEP = 1.0F / 60.0F;
inline constexpr float GRAVITY = 9.81F;

/// Every physical device of the machine that runs gfx.
inline auto
physical_devices() -> std::vector<std::size_t>
{
    return usable_physical_devices();
}

/// A rectangle's corners.
inline auto
rectangle(float minimum_x,
          float minimum_z,
          float maximum_x,
          float maximum_z) -> std::vector<WaterPoint>
{
    return {{.x = minimum_x, .z = minimum_z}, {.x = maximum_x, .z = minimum_z}, {.x = maximum_x, .z = maximum_z}, {.x = minimum_x, .z = maximum_z}};
}

/// A cell read back: its center, bed, depth and momentum.
struct Cell
{
    float x = 0.0F;
    float z = 0.0F;
    float size = 0.0F;
    float bed = 0.0F;
    float depth = 0.0F;
    float momentum_x = 0.0F;
    float momentum_z = 0.0F;
};

/// Every cell of @p tiles inside the domain.
inline auto
cells_of(const std::vector<gpu::WaterTileContents>& tiles) -> std::vector<Cell>
{
    std::vector<Cell> cells;
    for (const gpu::WaterTileContents& tile : tiles)
    {
        for (std::uint32_t index = 0; index < tile.depths.size(); ++index)
        {
            if (index % WATER_TILE_CELLS >= tile.cells_x || index / WATER_TILE_CELLS >= tile.cells_z)
            {
                EXPECT_EQ(tile.depths[index], 0.0F) << "water beyond the domain";
                continue;
            }
            cells.push_back({.x = tile.minimum_x + (static_cast<float>(index % WATER_TILE_CELLS) + 0.5F) * tile.cell_size,
                             .z = tile.minimum_z + (static_cast<float>(index / WATER_TILE_CELLS) + 0.5F) * tile.cell_size,
                             .size = tile.cell_size,
                             .bed = tile.beds[index],
                             .depth = tile.depths[index],
                             .momentum_x = tile.momenta_x[index],
                             .momentum_z = tile.momenta_z[index]});
        }
    }
    return cells;
}

/// The volume of @p cells.
inline auto
volume_of(const std::vector<Cell>& cells) -> double
{
    double volume = 0.0;
    for (const Cell& cell : cells)
    {
        volume += static_cast<double>(cell.depth) * cell.size * cell.size;
    }
    return volume;
}

/// The depth @p distance meters beyond a dam of @p upstream meters of water over a dry bed, @p time seconds after it broke
/// (Ritter 1892).
inline auto
ritter_depth(double upstream,
             double distance,
             double time) -> double
{
    const double wave = std::sqrt(GRAVITY * upstream);
    const double place = distance / time;
    if (place <= -wave)
    {
        return upstream;
    }
    if (place >= 2.0 * wave)
    {
        return 0.0;
    }
    const double speed = 2.0 * wave - place;
    return speed * speed / (9.0 * GRAVITY);
}

/// Stoker's solution (1957) of a dam of @p upstream meters breaking over @p downstream meters of still water: the depth
/// between the rarefaction and the shock, the water's speed there and the shock's.
struct Stoker
{
    double upstream = 0.0;
    double downstream = 0.0;
    double middle = 0.0;
    double speed = 0.0;
    double shock = 0.0;

    Stoker(double above,
           double below)
        : upstream{above}
        , downstream{below}
    {
        // The depth at which the speed behind the rarefaction is the one behind the shock.
        double low = below;
        double high = above;
        for (int step = 0; step < 100; ++step)
        {
            middle = 0.5 * (low + high);
            const double behind_rarefaction = 2.0 * (std::sqrt(GRAVITY * above) - std::sqrt(GRAVITY * middle));
            const double behind_shock = (middle - below) * std::sqrt(0.5 * GRAVITY * (1.0 / middle + 1.0 / below));
            (behind_rarefaction > behind_shock ? low : high) = middle;
            speed = behind_rarefaction;
        }
        shock = middle * speed / (middle - below);
    }

    [[nodiscard]] auto depth(double distance,
                             double time) const -> double
    {
        const double wave = std::sqrt(GRAVITY * upstream);
        const double place = distance / time;
        if (place <= -wave)
        {
            return upstream;
        }
        if (place <= speed - std::sqrt(GRAVITY * middle))
        {
            const double behind = 2.0 * wave - place;
            return behind * behind / (9.0 * GRAVITY);
        }
        return place <= shock ? middle : downstream;
    }
};

/// A world on each GPU, with the validation layers.
class WaterTest : public VulkanDeviceTest,
                  public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    [[nodiscard]] auto world(std::uint32_t sub_steps = 4) -> std::unique_ptr<PhysicsWorld>
    {
        return gpu::create_physics_world({.gravity = {.y = -GRAVITY}, .solver = {.sub_steps = sub_steps}}, *m_device);
    }

    static void run(PhysicsWorld& world,
                    std::uint32_t steps)
    {
        for (std::uint32_t step = 0; step < steps; ++step)
        {
            world.step(STEP);
        }
    }

    /// A channel 64 m long and 8 m wide of 0.25 m cells, the dam across its middle (@p along_x: the water runs along x).
    /// (Simulated whole though it rests.)
    static auto channel(bool along_x) -> gpu::WaterDescription
    {
        const gpu::WaterDomain domain = along_x ? gpu::WaterDomain{.minimum_x = -32.0F, .minimum_z = 0.0F, .size_x = 64.0F, .size_z = 8.0F}
                                                : gpu::WaterDomain{.minimum_x = 0.0F, .minimum_z = -32.0F, .size_x = 8.0F, .size_z = 64.0F};
        return {.domain = domain, .coarsest_level = 0, .still_speed = 0.0F, .parameters = {.manning_coefficient = 0.0F}, .debug_name = "channel"};
    }

    /// The reservoir of a channel's dam.
    static auto reservoir(bool along_x) -> std::vector<WaterPoint>
    {
        return along_x ? rectangle(-33.0F, -1.0F, 0.0F, 9.0F) : rectangle(-1.0F, -33.0F, 9.0F, 0.0F);
    }
};

} // namespace gfx::tests::water
