/// @file water.cppm
/// @brief The gfx water library: rivers and lakes as depth-averaged shallow water, simulated by compute passes on any device of
///        the graphics library, whatever its backend (`import gfx.water;`). Design: docs/water-design.md.
///
/// - Water: a water, its bed, its regions and boundaries, what it reports and what it shows (:water);
/// - WaterSimulation: steps waters on their own, with no physics world, and the bodies an engine puts in them (:simulation);
/// - WaterSolver: what steps a water, for those who own the steps: GPU physics worlds, engines (:solver);
/// - bake_bathymetry(): the ground of a physics world, of any backend, as a water's bed.
///
/// In a physics world, of any backend, WorldWaters (gfx.water.physics) makes waters that move inside the world's steps, its colliders
/// standing in them and its bodies floating. A water's drawing data is read through shaders/include/gfx/water/water.glsl.
export module gfx.water;

import std;
export import gfx.core.math;
export import gfx.water.enums;
export import gfx.water.handles;
export import gfx.water.errors;
export import gfx.physics.shapes;
export import :water;
export import :solver;
export import :simulation;
import gfx.physics.enums;
import gfx.physics.interface;

export namespace gfx::water
{

/// @brief What bake_bathymetry() samples.
struct BathymetryBakeDescription
{
    WaterDomain area{};                                    ///< Where.
    float spacing = 0.5F;                                  ///< Meters between neighboring heights.
    physics::LayerMask layers = physics::ALL_LAYERS;       ///< The ground: colliders of these layers (a category in it).
    float highest = 1000.0F;                               ///< The ground lies between these heights.
    float lowest = -1000.0F;
    float missing = 0.0F;                                  ///< The height where there is none.
};

/// @brief The ground of @p world (of any physics backend, as its last completed step left it) as a water's bed
///        (Water::set_bathymetry()): the highest collider of the layers at each point of a grid over the area, so that the bed
///        and what bodies collide with agree. Call between steps; a ray is cast for each point, on the calling thread.
/// @throws WaterError if the area, the spacing or the heights are not finite or the area is empty.
[[nodiscard]] auto bake_bathymetry(const physics::PhysicsWorld& world,
                                   const BathymetryBakeDescription& description) -> Bathymetry;

} // namespace gfx::water
