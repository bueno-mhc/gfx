// bake_bathymetry(): a physics world's ground sampled by rays straight down.
module gfx.water;

import std;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.interface;
import gfx.physics.primitives;

namespace gfx::water
{

auto
bake_bathymetry(const physics::PhysicsWorld& world,
                const BathymetryBakeDescription& description) -> Bathymetry
{
    const WaterDomain& area = description.area;
    const bool finite = std::ranges::all_of(std::array{area.minimum_x, area.minimum_z, area.size_x, area.size_z, description.spacing, description.highest,
                                                       description.lowest, description.missing},
                                            [](float value) { return std::isfinite(value); });
    if (!finite || area.size_x <= 0.0F || area.size_z <= 0.0F || description.spacing <= 0.0F || description.lowest >= description.highest)
    {
        throw WaterError({.operation = "bake_bathymetry",
                          .problem = std::format("an area of {} m x {} m at ({}, {}) sampled every {} m between the heights {} and {}", area.size_x, area.size_z,
                                                   area.minimum_x, area.minimum_z, description.spacing, description.lowest, description.highest),
                          .suggestion = "give an area and a spacing of positive sizes, and finite heights"});
    }
    const auto points = [&description](float size) { return static_cast<std::uint32_t>(std::ceil(size / description.spacing)) + 1; };
    Bathymetry bed{.minimum_x = area.minimum_x, .minimum_z = area.minimum_z, .spacing = description.spacing, .count_x = points(area.size_x), .count_z = points(area.size_z)};
    bed.heights.reserve(std::size_t{bed.count_x} * bed.count_z);
    const physics::QueryOptions options{.filter = {.category = physics::ALL_LAYERS, .mask = description.layers}, .engine = physics::QueryEngine::ABSTRACTION};
    for (std::uint32_t z = 0; z < bed.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < bed.count_x; ++x)
        {
            const physics::Ray down{.origin = {bed.minimum_x + static_cast<float>(x) * bed.spacing, description.highest, bed.minimum_z + static_cast<float>(z) * bed.spacing},
                           .direction = {0.0F, -1.0F, 0.0F}};
            const physics::QueryResult<physics::RayHit> hit = world.ray_cast(down, description.highest - description.lowest, options);
            bed.heights.push_back(hit ? hit->point.y : description.missing);
        }
    }
    return bed;
}

} // namespace gfx::water
