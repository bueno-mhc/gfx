// The debug lines of a water the CPU draws (docs/water-design.md A10): what it decided of the tiles, what is around them and
// what the last completed step found of the bodies. Nothing here reaches the simulation.
module gfx.water;

import std;
import gfx.core.math;
import gfx.interface;
import gfx.water.enums;
import gfx.physics.handles;
import gfx.physics.debug_draw;
import gfx.physics.primitives;
import gfx.physics.gpu_common;
import :water;
import :views;

namespace gfx::water
{

using physics::Aabb;
using physics::DebugColor;
using physics::DebugLines;
using physics::Obb;

namespace
{

// Colors.
constexpr DebugColor SEAM_COLOR{.red = 255, .green = 70, .blue = 200};
constexpr DebugColor TRIGGER_COLOR{.red = 255, .green = 150, .blue = 30};
constexpr DebugColor OBSTACLE_TRIGGER_COLOR{.red = 190, .green = 140, .blue = 90};
constexpr DebugColor SHORELINE_COLOR{.red = 250, .green = 225, .blue = 90};
constexpr DebugColor APPEARED_COLOR{.red = 70, .green = 255, .blue = 110};
constexpr DebugColor GONE_COLOR{.red = 255, .green = 70, .blue = 60};
constexpr DebugColor STILL_COLOR{.red = 120, .green = 125, .blue = 140};
constexpr DebugColor ABOVE_COLOR{.red = 190, .green = 190, .blue = 190};
constexpr DebugColor THROUGH_COLOR{.red = 255, .green = 165, .blue = 0};
constexpr DebugColor BELOW_COLOR{.red = 60, .green = 120, .blue = 255};
constexpr DebugColor FLOOD_COLOR{.red = 120, .green = 210, .blue = 255};
constexpr DebugColor INFLOW_COLOR{.red = 60, .green = 230, .blue = 120};
constexpr DebugColor OUTFLOW_COLOR{.red = 240, .green = 90, .blue = 70};
constexpr DebugColor WEIR_COLOR{.red = 255, .green = 220, .blue = 60};
constexpr DebugColor SPONGE_COLOR{.red = 160, .green = 130, .blue = 255};
constexpr DebugColor LIFT_COLOR{.red = 80, .green = 255, .blue = 120};
constexpr DebugColor DRAG_COLOR{.red = 255, .green = 80, .blue = 80};
constexpr DebugColor TOTAL_COLOR{.red = 255, .green = 255, .blue = 255};
constexpr DebugColor VOLUME_COLOR{.red = 110, .green = 130, .blue = 160};
constexpr DebugColor SUBMERGED_COLOR{.red = 40, .green = 150, .blue = 255};
constexpr DebugColor ADDED_MASS_COLOR{.red = 200, .green = 110, .blue = 255};
constexpr DebugColor STIRRING_COLOR{.red = 255, .green = 60, .blue = 220};

/// A level's color.
constexpr std::array LEVEL_COLORS{DebugColor{.red = 235, .green = 60, .blue = 60},  DebugColor{.red = 245, .green = 160, .blue = 50}, DebugColor{.red = 230, .green = 225, .blue = 70},
                                  DebugColor{.red = 80, .green = 210, .blue = 100}, DebugColor{.red = 60, .green = 180, .blue = 235}, DebugColor{.red = 90, .green = 100, .blue = 240},
                                  DebugColor{.red = 180, .green = 90, .blue = 235}, DebugColor{.red = 235, .green = 120, .blue = 190}};
static_assert(LEVEL_COLORS.size() == WATER_MAXIMUM_LEVEL + 1);

/// Seconds a tile that came or went is shown.
constexpr float PULSE_SECONDS = 0.6F;
/// A body that moves this fast through the water, in m/s, is as bright as they get (RIPPLES); one at rest has this share of it.
constexpr float STIRRING_SPEED = 1.0F;
constexpr float STIRRING_LEAST = 0.3F;
/// Lines lie this far over what they outline.
constexpr float LINE_LIFT = 0.03F;

[[nodiscard]] constexpr auto
dimmed(DebugColor color,
       float share) noexcept -> DebugColor
{
    const auto scaled = [share](std::uint8_t value) { return static_cast<std::uint8_t>(static_cast<float>(value) * share); };
    return {.red = scaled(color.red), .green = scaled(color.green), .blue = scaled(color.blue), .alpha = color.alpha};
}

/// The outline of a rectangle of the horizontal plane.
void
add_outline(DebugLines& lines,
            WaterPoint minimum,
            WaterPoint maximum,
            float height,
            DebugColor color)
{
    const std::array corners{Vector3{minimum.x, height, minimum.z}, Vector3{maximum.x, height, minimum.z}, Vector3{maximum.x, height, maximum.z}, Vector3{minimum.x, height, maximum.z}};
    for (std::size_t corner = 0; corner < corners.size(); ++corner)
    {
        lines.add_line(corners[corner], corners[(corner + 1) % corners.size()], color);
    }
}

/// Where a tile is, in an order.
[[nodiscard]] auto
place_of(const WaterViewTile& tile) noexcept -> std::tuple<std::uint32_t, float, float>
{
    return {tile.level, tile.minimum.x, tile.minimum.z};
}

/// The radius of a ball.
[[nodiscard]] auto
radius_of(float volume) noexcept -> float
{
    return std::cbrt(std::max(volume, 0.0F) * 3.0F / (4.0F * std::numbers::pi_v<float>));
}

/// A ball as three circles.
void
add_ball(DebugLines& lines,
         Vector3 center,
         float radius,
         DebugColor color)
{
    for (const Vector3 normal : {Vector3{1, 0, 0}, Vector3{0, 1, 0}, Vector3{0, 0, 1}})
    {
        lines.add_circle(center, normal, radius, color, 24);
    }
}

} // namespace

void
WaterViews::draw_lines(const WaterViewScene& scene)
{
    // The tiles.
    for (const WaterViewTile& tile : scene.tiles)
    {
        const float height = tile.height + LINE_LIFT;
        if (shows(WaterDebugView::QUADTREE))
        {
            const DebugColor color = LEVEL_COLORS[std::min<std::size_t>(tile.level, LEVEL_COLORS.size() - 1)];
            add_outline(m_lines, tile.minimum, tile.maximum, height, tile.wet ? color : dimmed(color, 0.4F));
        }
        if (shows(WaterDebugView::LOD_SEAMS))
        {
            const WaterPoint middle{.x = 0.5F * (tile.minimum.x + tile.maximum.x), .z = 0.5F * (tile.minimum.z + tile.maximum.z)};
            for (std::size_t side = 0; side < 4; ++side)
            {
                for (std::uint32_t half = 0; half < 2; ++half)
                {
                    if (((tile.coarser[side] >> half) & 1U) == 0)
                    {
                        continue;
                    }
                    const bool across_x = side < 2;
                    const bool high = side % 2 != 0;
                    const float fixed = across_x ? (high ? tile.maximum.x : tile.minimum.x) : (high ? tile.maximum.z : tile.minimum.z);
                    const float from = across_x ? (half == 0 ? tile.minimum.z : middle.z) : (half == 0 ? tile.minimum.x : middle.x);
                    const float to = across_x ? (half == 0 ? middle.z : tile.maximum.z) : (half == 0 ? middle.x : tile.maximum.x);
                    const auto at = [&](float along) { return across_x ? Vector3{fixed, height + LINE_LIFT, along} : Vector3{along, height + LINE_LIFT, fixed}; };
                    m_lines.add_line(at(from), at(to), SEAM_COLOR);
                }
            }
        }
        if (shows(WaterDebugView::LOD_REFINEMENT_TRIGGERS) && tile.shoreline)
        {
            add_outline(m_lines, tile.minimum, tile.maximum, height, SHORELINE_COLOR);
        }
        if (shows(WaterDebugView::FLOOD_ENVELOPE) && tile.expected)
        {
            add_outline(m_lines, tile.minimum, tile.maximum, height, FLOOD_COLOR);
        }
    }

    // The tiles that came and went.
    if (shows(WaterDebugView::TILE_ACTIVITY))
    {
        std::erase_if(m_pulses, [&](Pulse& pulse) {
            pulse.age += scene.step_seconds;
            return pulse.age > PULSE_SECONDS;
        });
        std::vector<WaterViewTile> now{scene.tiles.begin(), scene.tiles.end()};
        std::ranges::sort(now, {}, place_of);
        const auto note = [this](const std::vector<WaterViewTile>& tiles, const std::vector<WaterViewTile>& others, bool appeared) {
            for (const WaterViewTile& tile : tiles)
            {
                if (!std::ranges::binary_search(others, place_of(tile), {}, place_of))
                {
                    m_pulses.push_back({.minimum = tile.minimum, .maximum = tile.maximum, .height = tile.height, .appeared = appeared});
                }
            }
        };
        if (!m_tiles_before.empty())
        {
            note(now, m_tiles_before, true);
            note(m_tiles_before, now, false);
        }
        for (const WaterViewTile& tile : scene.tiles)
        {
            if (tile.still)
            {
                add_outline(m_lines, tile.minimum, tile.maximum, tile.height + LINE_LIFT, STILL_COLOR);
            }
        }
        m_tiles_before = std::move(now);
        for (const Pulse& pulse : m_pulses)
        {
            const float left = 1.0F - pulse.age / PULSE_SECONDS;
            add_outline(m_lines, pulse.minimum, pulse.maximum, pulse.height + LINE_LIFT + 0.3F * left, dimmed(pulse.appeared ? APPEARED_COLOR : GONE_COLOR, 0.3F + 0.7F * left));
        }
    }
    else
    {
        m_pulses.clear();
        m_tiles_before.clear();
    }

    // What is around it: what asks for finer tiles, what stands in the water, over it or under it.
    for (const WaterViewBox& box : m_boxes)
    {
        if (shows(WaterDebugView::LOD_REFINEMENT_TRIGGERS))
        {
            const float reach = box.moving ? scene.influence : 0.0F;
            m_lines.add_box(Aabb{.minimum = box.minimum - Vector3{reach, 0.0F, reach}, .maximum = box.maximum + Vector3{reach, 0.0F, reach}},
                            box.moving ? TRIGGER_COLOR : OBSTACLE_TRIGGER_COLOR);
        }
        if (shows(WaterDebugView::VERTICAL_OVERLAP))
        {
            const std::uint32_t over = scene.tile_at({.x = 0.5F * (box.minimum.x + box.maximum.x), .z = 0.5F * (box.minimum.z + box.maximum.z)});
            const WaterViewTile* tile = over < scene.tiles.size() ? &scene.tiles[over] : nullptr;
            const bool above = tile == nullptr || !tile->wet || box.minimum.y > tile->surface_maximum;
            const bool below = !above && box.maximum.y < tile->surface_minimum;
            m_lines.add_box(Aabb{.minimum = box.minimum, .maximum = box.maximum}, above ? ABOVE_COLOR : (below ? BELOW_COLOR : THROUGH_COLOR));
        }
    }

    // What water may rise to, and where it runs in and out.
    if (shows(WaterDebugView::FLOOD_ENVELOPE))
    {
        for (const WaterRegionDescription& region : scene.regions)
        {
            for (std::size_t corner = 0; region.flood_level.has_value() && corner < region.area.size(); ++corner)
            {
                const WaterPoint from = region.area[corner];
                const WaterPoint to = region.area[(corner + 1) % region.area.size()];
                m_lines.add_line({from.x, *region.flood_level, from.z}, {to.x, *region.flood_level, to.z}, FLOOD_COLOR);
            }
        }
    }
    if (shows(WaterDebugView::BOUNDARY_CONDITIONS))
    {
        for (const WaterBoundaryDescription& boundary : scene.boundaries)
        {
            const WaterPoint middle{.x = 0.5F * (boundary.first.x + boundary.second.x), .z = 0.5F * (boundary.first.z + boundary.second.z)};
            const std::uint32_t over = scene.tile_at(middle);
            const bool inflow = boundary.kind == WaterBoundaryKind::INFLOW_DISCHARGE || boundary.kind == WaterBoundaryKind::INFLOW_LEVEL;
            const bool leveled = boundary.kind != WaterBoundaryKind::INFLOW_DISCHARGE && boundary.kind != WaterBoundaryKind::OUTFLOW_FREE;
            const float height = leveled ? boundary.level : (over < scene.tiles.size() ? scene.tiles[over].height : m_description->bed);
            const DebugColor color = boundary.kind == WaterBoundaryKind::WEIR ? WEIR_COLOR : (inflow ? INFLOW_COLOR : OUTFLOW_COLOR);
            const Vector3 first{boundary.first.x, height + LINE_LIFT, boundary.first.z};
            const Vector3 second{boundary.second.x, height + LINE_LIFT, boundary.second.z};
            m_lines.add_line(first, second, color);
            m_lines.add_cross(first, 0.5F, color);
            m_lines.add_cross(second, 0.5F, color);
            const WaterPoint along{.x = boundary.second.x - boundary.first.x, .z = boundary.second.z - boundary.first.z};
            const float length = std::hypot(along.x, along.z);
            const Vector3 across = length > 0.0F ? Vector3{-along.z / length, 0.0F, along.x / length} : Vector3{0.0F, 1.0F, 0.0F};
            const Vector3 center{middle.x, height + LINE_LIFT, middle.z};
            if (boundary.kind != WaterBoundaryKind::WEIR)
            {
                // (Into the domain, or out of it.)
                const WaterDomain& domain = m_description->domain;
                const Vector3 inward{domain.minimum_x + 0.5F * domain.size_x - middle.x, 0.0F, domain.minimum_z + 0.5F * domain.size_z - middle.z};
                const Vector3 into = dot(inward, across) >= 0.0F ? across : across * -1.0F;
                const Vector3 tip = center + into * 1.5F;
                m_lines.add_arrow(inflow ? center : tip, inflow ? tip : center, color, 0.4F);
                if (boundary.sponge_width > 0.0F)
                {
                    const Vector3 reach = into * boundary.sponge_width;
                    m_lines.add_line(first + reach, second + reach, SPONGE_COLOR);
                    m_lines.add_line(first, first + reach, SPONGE_COLOR);
                    m_lines.add_line(second, second + reach, SPONGE_COLOR);
                }
            }
        }
    }

    // The bodies in it.
    const float density = scene.density;
    for (const WaterBodyState& body : scene.bodies)
    {
        const auto found = std::ranges::find(m_centers, body.body, &WaterViewBody::body);
        if (found == m_centers.end())
        {
            continue;
        }
        const float radius = radius_of(found->volume);
        if (shows(WaterDebugView::BUOYANCY_FORCES))
        {
            // A force as strong as the weight of the water the whole body would displace: as long as three of its radii.
            const float scale = 3.0F * radius / std::max(density * std::max(scene.gravity, 1.0F) * found->volume, 1e-6F);
            const float head = 0.3F * radius;
            m_lines.add_arrow(found->center, found->center + Vector3{0.0F, body.force.y, 0.0F} * scale, LIFT_COLOR, head);
            m_lines.add_arrow(found->center, found->center + Vector3{body.force.x, 0.0F, body.force.z} * scale, DRAG_COLOR, head);
            m_lines.add_arrow(found->center, found->center + body.force * scale, TOTAL_COLOR, head);
        }
        if (shows(WaterDebugView::SUBMERGED_VOLUME))
        {
            add_ball(m_lines, found->center, radius, VOLUME_COLOR);
            add_ball(m_lines, found->center, radius_of(body.submerged_volume), SUBMERGED_COLOR);
        }
        if (shows(WaterDebugView::RIPPLES))
        {
            // Where the step took it; how it moves through the water (bobs, too).
            const Vector3 through = found->velocity - Vector3{body.water_velocity.x, 0.0F, body.water_velocity.z};
            const float speed = length(through);
            const DebugColor color = dimmed(STIRRING_COLOR, STIRRING_LEAST + (1.0F - STIRRING_LEAST) * std::min(speed / STIRRING_SPEED, 1.0F));
            const Transform pose{.position = found->center + found->velocity * scene.step_seconds, .orientation = found->orientation};
            m_lines.add_box(Obb::from_aabb(found->bounds.expanded(LINE_LIFT), pose), color);
            if (speed > 0.05F * STIRRING_SPEED)
            {
                m_lines.add_arrow(pose.position, pose.position + through * (radius + 0.5F * speed) * (1.0F / speed), color, 0.3F * radius);
            }
        }
        if (shows(WaterDebugView::ADDED_MASS))
        {
            add_ball(m_lines, found->center, radius_of(body.added_mass / std::max(density, 1e-3F)), ADDED_MASS_COLOR);
        }
    }
}

} // namespace gfx::water
