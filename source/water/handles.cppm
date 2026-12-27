/// @file handles.cppm
/// @brief The handles of the gfx water library: one tag per kind, so that kinds cannot be mixed. Handle<Tag> comes from
///        gfx.core.handles, which this module re-exports: a slot index and a generation that detects stale handles.
export module gfx.water.handles;

import std;
export import gfx.core.handles;

export namespace gfx::water
{

/// @brief Tag of WaterRegionHandle.
struct WaterRegionTag
{
    static constexpr std::string_view NAME = "WaterRegion"; ///< Used in messages.
};

/// @brief Tag of WaterBoundaryHandle.
struct WaterBoundaryTag
{
    static constexpr std::string_view NAME = "WaterBoundary"; ///< Used in messages.
};

/// @brief Tag of WaterObstacleHandle.
struct WaterObstacleTag
{
    static constexpr std::string_view NAME = "WaterObstacle"; ///< Used in messages.
};

/// @brief Tag of WaterBodyHandle.
struct WaterBodyTag
{
    static constexpr std::string_view NAME = "WaterBody"; ///< Used in messages.
};

using WaterRegionHandle = Handle<WaterRegionTag>;     ///< Names a region of a Water.
using WaterBoundaryHandle = Handle<WaterBoundaryTag>; ///< Names an inflow, an outflow or a weir of a Water.
using WaterObstacleHandle = Handle<WaterObstacleTag>; ///< Names what stands in the waters of a WaterSimulation.
using WaterBodyHandle = Handle<WaterBodyTag>;         ///< Names a body that floats in the waters of a WaterSimulation.

} // namespace gfx::water

// Every handle instantiated here, once: the modules that use them share these instantiations instead of each making its own,
// which GCC 16 fails to merge (§6.13 of the project memory).
template class gfx::Handle<gfx::water::WaterRegionTag>;
template class gfx::Handle<gfx::water::WaterBoundaryTag>;
template class gfx::Handle<gfx::water::WaterObstacleTag>;
template class gfx::Handle<gfx::water::WaterBodyTag>;
