// The convex pieces of the colliders around a water, as its solver takes them.
module gfx.water;

import std;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.gpu_common;
import gfx.physics.primitives;
import gfx.physics.shapes;
import gfx.water.enums;
import :solver;

namespace gfx::water
{

using namespace physics;
using physics::gpu_common::GpuShapeTable;

namespace
{

/// The least horizontal width of a convex shape turned by @p orientation.
[[nodiscard]] auto
least_width(const Shape& shape,
            Quaternion orientation) -> float
{
    const Quaternion back = conjugate(orientation);
    return std::visit(
        [back]<class Geometry>(const Geometry& geometry) -> float {
            if constexpr (ConvexShape<Geometry>)
            {
                const auto width = [&](float angle) {
                    const Vector3 axis = rotate(back, Vector3{std::cos(angle), 0.0F, std::sin(angle)});
                    return dot(geometry.support(axis) - geometry.support(-axis), axis) + 2.0F * geometry.margin();
                };

                // The narrowest of a few directions, then narrower ones around it (a long wall is thin in one only).
                constexpr std::uint32_t DIRECTIONS = 32;
                constexpr float APART = std::numbers::pi_v<float> / static_cast<float>(DIRECTIONS);
                float best = 0.0F;
                float least = std::numeric_limits<float>::infinity();
                for (std::uint32_t direction = 0; direction < DIRECTIONS; ++direction)
                {
                    const float angle = static_cast<float>(direction) * APART;
                    if (const float found = width(angle); found < least)
                    {
                        least = found;
                        best = angle;
                    }
                }
                float low = best - APART;
                float high = best + APART;
                for (int step = 0; step < 24; ++step)
                {
                    const float third = (high - low) / 3.0F;
                    (width(low + third) < width(high - third) ? high : low) = width(low + third) < width(high - third) ? high - third : low + third;
                }
                return std::min(least, width(0.5F * (low + high)));
            }
            else
            {
                return std::numeric_limits<float>::infinity();
            }
        },
        shape.geometry());
}

} // namespace

auto
reach_of(const Shape& shape) noexcept -> float
{
    const Aabb bounds = shape.bounds();
    return length(component_maximum(component_absolute(bounds.minimum), component_absolute(bounds.maximum)));
}

auto
way_of(Vector3 position,
       Vector3 velocity,
       float radius,
       float ahead,
       float fall_acceleration) noexcept -> WaterTrigger
{
    const float fall = 0.5F * fall_acceleration * ahead * ahead;
    const Vector3 goes_to = position + velocity * ahead - Vector3{0.0F, fall, 0.0F};
    const Vector3 around{radius, radius, radius};
    return {.minimum = component_minimum(position, goes_to) - around,
            .maximum = component_maximum(position, goes_to) + around,
            .plunges = std::abs(velocity.y) > WATER_PLUNGE_SPEED};
}

void
append_obstacles(const GpuShapeTable& shapes,
                 const Shape& shape,
                 std::uint32_t index,
                 const Transform& pose,
                 bool kinematic,
                 LayerMask layers,
                 std::vector<WaterObstacle>& obstacles)
{
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        for (std::uint32_t child = 0; child < compound->children().size(); ++child)
        {
            const CompoundChild& piece = compound->children()[child];
            append_obstacles(shapes, *piece.shape, shapes.child(index, child), pose * piece.pose, kinematic, layers, obstacles);
        }
        return;
    }
    if (!shape.is_convex())
    {
        return;
    }
    const Aabb box = shape.bounds(pose);
    obstacles.push_back({.pose = pose,
                         .shape = index,
                         .minimum = box.minimum,
                         .maximum = box.maximum,
                         .width = least_width(shape, pose.orientation),
                         .kinematic = kinematic,
                         .layers = layers});
}

void
append_pieces(const GpuShapeTable& shapes,
              const Shape& shape,
              std::uint32_t index,
              const Transform& pose,
              LayerMask layers,
              std::vector<WaterPiece>& pieces)
{
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        for (std::uint32_t child = 0; child < compound->children().size(); ++child)
        {
            const CompoundChild& piece = compound->children()[child];
            append_pieces(shapes, *piece.shape, shapes.child(index, child), pose * piece.pose, layers, pieces);
        }
        return;
    }
    if (shape.is_convex())
    {
        const Obb box = Obb::from_aabb(shape.bounds(), pose);
        Aabb bounds = Aabb::empty();
        for (std::size_t corner = 0; corner < 8; ++corner)
        {
            bounds = bounds.merged(box.corner(corner));
        }
        pieces.push_back({.pose = pose, .shape = index, .kind = shape.kind(), .volume = shape.mass_properties(1.0F).mass, .reach = reach_of(shape), .bounds = bounds, .layers = layers});
    }
}

} // namespace gfx::water
