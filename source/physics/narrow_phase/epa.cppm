/// @file epa.cppm
/// @brief EPA (expanding polytope algorithm): from GJK's final simplex around the origin, grows a polytope inside the
///        Minkowski difference of two overlapping cores until its face nearest the origin is on the difference's
///        boundary — the penetration depth, the normal (from the first shape to the second) and the deepest points of
///        each core. Fixed storage (MAXIMUM_EPA_VERTICES, MAXIMUM_EPA_FACES), constexpr.
export module gfx.physics.narrow_phase:epa;

import std;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.primitives;
import :gjk;

export namespace gfx::physics
{

/// @brief What EPA found.
struct EpaResult
{
    EpaStatus status = EpaStatus::CONVERGED; ///< How it ended.
    Vector3 normal{.y = 1.0F};               ///< Moving the second shape by depth along it separates the cores.
    float depth = 0.0F;                      ///< The penetration of the cores, at least 0.
    Vector3 point_first{};                   ///< The first core's deepest point (world space).
    Vector3 point_second{};                  ///< The second core's.
    std::uint32_t iterations = 0;            ///< Support points asked for.
};

namespace epa_detail
{

/// A face of the polytope: counter-clockwise seen from outside, its outward normal and distance from the origin.
struct Face
{
    std::array<std::uint16_t, 3> vertex{};
    Vector3 normal{};
    float distance = 0.0F;
    bool alive = false;
};

/// The polytope.
struct Polytope
{
    std::array<SupportPoint, MAXIMUM_EPA_VERTICES> vertices{};
    std::array<Face, MAXIMUM_EPA_FACES> faces{};
    std::uint32_t vertex_count = 0;
    std::uint32_t face_count = 0;

    /// Adds the face (a, b, c); false when the storage is full.
    constexpr auto add_face(std::uint16_t a,
                            std::uint16_t b,
                            std::uint16_t c) noexcept -> bool
    {
        // Reuse a dead slot before growing.
        std::uint32_t slot = face_count;
        for (std::uint32_t index = 0; index < face_count; ++index)
        {
            if (!faces[index].alive)
            {
                slot = index;
                break;
            }
        }
        if (slot >= MAXIMUM_EPA_FACES)
        {
            return false;
        }
        const Vector3 pa = vertices[a].difference;
        const Vector3 normal = normalized(cross(vertices[b].difference - pa, vertices[c].difference - pa));
        faces[slot] = {.vertex = {a, b, c}, .normal = normal, .distance = dot(normal, pa), .alive = length_squared(normal) > 0.0F};
        face_count = std::max(face_count, slot + 1);
        return true;
    }

    /// The live face nearest the origin.
    [[nodiscard]] constexpr auto nearest() const noexcept -> std::uint32_t
    {
        std::uint32_t best = MAXIMUM_EPA_FACES;
        for (std::uint32_t index = 0; index < face_count; ++index)
        {
            if (faces[index].alive && (best == MAXIMUM_EPA_FACES || faces[index].distance < faces[best].distance))
            {
                best = index;
            }
        }
        return best;
    }
};

/// Whether the faces @p first and @p second share an edge (wound opposite ways, as neighbors on the polytope are).
[[nodiscard]] constexpr auto
share_edge(const Face& first,
           const Face& second) noexcept -> bool
{
    for (std::uint32_t corner = 0; corner < 3; ++corner)
    {
        for (std::uint32_t other = 0; other < 3; ++other)
        {
            if (first.vertex[corner] == second.vertex[(other + 1) % 3] && first.vertex[(corner + 1) % 3] == second.vertex[other])
            {
                return true;
            }
        }
    }
    return false;
}

/// The barycentric coordinates of @p point in the triangle (a, b, c).
[[nodiscard]] constexpr auto
barycentric(Vector3 point,
            Vector3 a,
            Vector3 b,
            Vector3 c) noexcept -> std::array<float, 3>
{
    const Vector3 v0 = b - a;
    const Vector3 v1 = c - a;
    const Vector3 v2 = point - a;
    const float d00 = dot(v0, v0);
    const float d01 = dot(v0, v1);
    const float d11 = dot(v1, v1);
    const float d20 = dot(v2, v0);
    const float d21 = dot(v2, v1);
    const float denominator = d00 * d11 - d01 * d01;
    if (!(std::abs(denominator) > 0.0F))
    {
        return {1.0F, 0.0F, 0.0F};
    }
    const float v = (d11 * d20 - d01 * d21) / denominator;
    const float w = (d00 * d21 - d01 * d20) / denominator;
    return {1.0F - v - w, v, w};
}

/// The barycentric coordinates of the point of the triangle (a, b, c) closest to @p point (Ericson, Real-Time Collision
/// Detection 5.1.5): within the triangle whatever the rounding, where barycentric() of a thin face's plane point may lie
/// far outside it.
[[nodiscard]] constexpr auto
closest_weights(Vector3 point,
                Vector3 a,
                Vector3 b,
                Vector3 c) noexcept -> std::array<float, 3>
{
    const Vector3 ab = b - a;
    const Vector3 ac = c - a;
    const Vector3 ap = point - a;
    const float d1 = dot(ab, ap);
    const float d2 = dot(ac, ap);
    if (d1 <= 0.0F && d2 <= 0.0F)
    {
        return {1.0F, 0.0F, 0.0F};
    }
    const Vector3 bp = point - b;
    const float d3 = dot(ab, bp);
    const float d4 = dot(ac, bp);
    if (d3 >= 0.0F && d4 <= d3)
    {
        return {0.0F, 1.0F, 0.0F};
    }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0F && d1 >= 0.0F && d3 <= 0.0F)
    {
        const float v = d1 / (d1 - d3);
        return {1.0F - v, v, 0.0F};
    }
    const Vector3 cp = point - c;
    const float d5 = dot(ab, cp);
    const float d6 = dot(ac, cp);
    if (d6 >= 0.0F && d5 <= d6)
    {
        return {0.0F, 0.0F, 1.0F};
    }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0F && d2 >= 0.0F && d6 <= 0.0F)
    {
        const float w = d2 / (d2 - d6);
        return {1.0F - w, 0.0F, w};
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0F && d4 - d3 >= 0.0F && d5 - d6 >= 0.0F)
    {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {0.0F, 1.0F - w, w};
    }
    const float scale = 1.0F / (va + vb + vc);
    const float v = vb * scale;
    const float w = vc * scale;
    return {1.0F - v - w, v, w};
}

/// Replaces @p polytope with the octahedron of @p difference's support points along the six axes, if that holds the
/// origin strictly inside and is convex: a start for EPA when GJK's simplex leaves the origin on the start's boundary
/// (expansions through an edge that holds the origin keep making faces through it).
template<class Difference>
constexpr auto
start_from_axes(const Difference& difference,
                Polytope& polytope) noexcept -> bool
{
    constexpr std::array<Vector3, 6> AXES{Vector3{.x = 1}, Vector3{.x = -1}, Vector3{.y = 1}, Vector3{.y = -1}, Vector3{.z = 1}, Vector3{.z = -1}};
    constexpr std::array<std::array<std::uint16_t, 3>, 8> FACES{{{0, 2, 4}, {2, 1, 4}, {1, 3, 4}, {3, 0, 4}, {2, 0, 5}, {1, 2, 5}, {3, 1, 5}, {0, 3, 5}}};

    // The six points, the faces wound outward (seen from their centroid).
    Polytope candidate{};
    Vector3 centroid{};
    float scale = 0.0F;
    for (const Vector3 axis : AXES)
    {
        const SupportPoint point = difference.support(axis);
        candidate.vertices[candidate.vertex_count++] = point;
        centroid += point.difference / 6.0F;
        scale = std::max(scale, length(point.difference));
    }
    for (const auto& face : FACES)
    {
        const Vector3 a = candidate.vertices[face[0]].difference;
        const bool inward = dot(cross(candidate.vertices[face[1]].difference - a, candidate.vertices[face[2]].difference - a), centroid - a) > 0.0F;
        candidate.add_face(face[0], inward ? face[2] : face[1], inward ? face[1] : face[2]);
    }

    // Usable when the origin is inside every face and no point is in front of a face.
    const float tolerance = 1e-5F * scale;
    for (std::uint32_t index = 0; index < candidate.face_count; ++index)
    {
        const Face& face = candidate.faces[index];
        if (!face.alive || face.distance <= tolerance)
        {
            return false;
        }
        for (std::uint32_t vertex = 0; vertex < candidate.vertex_count; ++vertex)
        {
            if (dot(face.normal, candidate.vertices[vertex].difference - candidate.vertices[face.vertex[0]].difference) > tolerance)
            {
                return false;
            }
        }
    }
    polytope = candidate;
    return true;
}

/// Where EPA measures from when the origin is on the boundary of the start tetrahedron @p polytope (its first four
/// vertices and their faces) and the axes' octahedron does not hold it: a point moved from the origin toward the
/// tetrahedron's centroid by EPA_ORIGIN_SHIFT × @p extent (at most halfway), strictly inside it. std::nullopt when the
/// origin is outside a face by more than the start's tolerance (no point between them is surely inside).
[[nodiscard]] constexpr auto
origin_shift(const Polytope& polytope,
             float extent) noexcept -> std::optional<Vector3>
{
    const float tolerance = 1e-5F * extent;
    for (std::uint32_t index = 0; index < polytope.face_count; ++index)
    {
        if (polytope.faces[index].alive && polytope.faces[index].distance < -tolerance)
        {
            return std::nullopt;
        }
    }
    const Vector3 centroid =
        (polytope.vertices[0].difference + polytope.vertices[1].difference + polytope.vertices[2].difference + polytope.vertices[3].difference) * 0.25F;
    const float reach = length(centroid);
    if (!(reach > 0.0F))
    {
        return std::nullopt;
    }
    return centroid * std::min(0.5F, EPA_ORIGIN_SHIFT * extent / reach);
}

} // namespace epa_detail

/// @brief EPA for the cores of @p first and @p second, which GJK (@p start) found overlapping.
template<ConvexShape First, ConvexShape Second>
[[nodiscard]] constexpr auto
epa(const First& first,
    const Transform& first_pose,
    const Second& second,
    const Transform& second_pose,
    const GjkResult& start) noexcept -> EpaResult
{
    const MinkowskiDifference<First, Second> difference{.first = first, .first_pose = first_pose, .second = second, .second_pose = second_pose};
    epa_detail::Polytope polytope{};
    EpaResult result{};

    // A tetrahedron from the simplex: points added along directions that give volume.
    std::array<SupportPoint, 4> tetrahedron{};
    std::uint32_t count = 0;
    for (std::uint32_t index = 0; index < start.simplex_size; ++index)
    {
        tetrahedron[count++] = start.simplex[index];
    }
    if (count == 4 && gjk_detail::is_sliver(tetrahedron))
    {
        // A sliver from GJK would start a polytope with no volume: grow one again from its first point.
        count = 1;
    }
    const auto add_distinct = [&](Vector3 direction) {
        const SupportPoint point = difference.support(direction);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (distance_squared(tetrahedron[index].difference, point.difference) <= 1e-12F)
            {
                return false;
            }
        }
        tetrahedron[count++] = point;
        return true;
    };
    constexpr std::array<Vector3, 6> AXES{Vector3{.x = 1}, Vector3{.x = -1}, Vector3{.y = 1}, Vector3{.y = -1}, Vector3{.z = 1}, Vector3{.z = -1}};
    if (count == 0)
    {
        add_distinct(AXES[0]);
    }
    for (std::size_t axis = 0; count == 1 && axis < AXES.size(); ++axis)
    {
        add_distinct(AXES[axis]);
    }
    if (count == 2)
    {
        const Vector3 line = tetrahedron[1].difference - tetrahedron[0].difference;
        const Vector3 across = any_perpendicular(line);
        const std::array<Vector3, 4> around{across, -across, cross(line, across), -cross(line, across)};
        for (std::size_t index = 0; count == 2 && index < around.size(); ++index)
        {
            const SupportPoint point = difference.support(around[index]);
            if (length_squared(cross(point.difference - tetrahedron[0].difference, line)) > 1e-12F * length_squared(line))
            {
                tetrahedron[count++] = point;
            }
        }
    }
    if (count == 3)
    {
        const Vector3 normal = cross(tetrahedron[1].difference - tetrahedron[0].difference, tetrahedron[2].difference - tetrahedron[0].difference);
        const SupportPoint up = difference.support(normal);
        const SupportPoint down = difference.support(-normal);
        const float up_height = std::abs(dot(up.difference - tetrahedron[0].difference, normal));
        const float down_height = std::abs(dot(down.difference - tetrahedron[0].difference, normal));
        if (std::max(up_height, down_height) > 1e-9F * length(normal))
        {
            tetrahedron[count++] = up_height >= down_height ? up : down;
        }
        else
        {
            // Flat: the cores only touch.
            result.status = EpaStatus::DEGENERATE;
            result.normal = normalized(normal);
            result.point_first = start.point_first;
            result.point_second = start.point_second;
            return result;
        }
    }
    if (count < 4)
    {
        result.status = EpaStatus::DEGENERATE;
        result.point_first = start.point_first;
        result.point_second = start.point_second;
        return result;
    }

    // The tetrahedron's faces, wound to face away from its fourth vertex.
    for (const SupportPoint& point : tetrahedron)
    {
        polytope.vertices[polytope.vertex_count++] = point;
    }
    const bool flip = dot(cross(tetrahedron[1].difference - tetrahedron[0].difference, tetrahedron[2].difference - tetrahedron[0].difference),
                          tetrahedron[3].difference - tetrahedron[0].difference)
                      > 0.0F;
    const auto b = static_cast<std::uint16_t>(flip ? 2 : 1);
    const auto c = static_cast<std::uint16_t>(flip ? 1 : 2);
    polytope.add_face(0, b, c);
    polytope.add_face(0, 3, b);
    polytope.add_face(b, 3, c);
    polytope.add_face(c, 3, 0);

    // The origin on the start's boundary (GJK stops as soon as its simplex reaches the origin): the octahedron of the
    // axes' support points starts instead when it holds the origin. When it does not (ties of a box aligned with the axes
    // collapse it; an origin just inside a face is rarely inside it), EPA measures from a point moved into the tetrahedron
    // (epa_detail::origin_shift): faces through an edge that holds the origin otherwise keep coming back, and a box resting
    // 0.01 mm deep on a triangle got a diagonal normal and 0.39 m of depth.
    float extent = 0.0F;
    for (const SupportPoint& point : tetrahedron)
    {
        extent = std::max(extent, length(point.difference));
    }
    Vector3 shift{};
    bool shifted = false;
    if (const std::uint32_t closest_face = polytope.nearest();
        closest_face < MAXIMUM_EPA_FACES && polytope.faces[closest_face].distance <= 1e-5F * extent && !epa_detail::start_from_axes(difference, polytope))
    {
        if (const std::optional<Vector3> moved = epa_detail::origin_shift(polytope, extent))
        {
            // Every distance from the moved point: the vertices moved by -shift, the faces made again.
            shift = *moved;
            shifted = true;
            polytope.face_count = 0;
            for (std::uint32_t index = 0; index < polytope.vertex_count; ++index)
            {
                polytope.vertices[index].difference -= shift;
            }
            polytope.add_face(0, b, c);
            polytope.add_face(0, 3, b);
            polytope.add_face(b, 3, c);
            polytope.add_face(c, 3, 0);
        }
    }

    // Expand: the nearest face's support point; stop when it adds (almost) nothing.
    std::array<std::pair<std::uint16_t, std::uint16_t>, MAXIMUM_EPA_FACES * 3> edges{};
    std::uint32_t nearest = polytope.nearest();
    result.status = EpaStatus::ITERATION_LIMIT;

    // The best face so far (the nearest face's distance only grows on a convex polytope: should it drop, near-coplanar
    // support points broke the polytope, and the face before stands).
    epa_detail::Face best{};
    std::array<SupportPoint, 3> best_corners{};
    const auto keep_best = [&] {
        best = polytope.faces[nearest];
        best_corners = {polytope.vertices[best.vertex[0]], polytope.vertices[best.vertex[1]], polytope.vertices[best.vertex[2]]};
    };
    if (nearest < MAXIMUM_EPA_FACES)
    {
        keep_best();
    }
    for (result.iterations = 0; result.iterations < MAXIMUM_EPA_VERTICES && nearest < MAXIMUM_EPA_FACES; ++result.iterations)
    {
        const epa_detail::Face face = polytope.faces[nearest];
        SupportPoint point = difference.support(face.normal);
        point.difference -= shift; // from the moved point (no shift: unchanged)
        const float reach = dot(point.difference, face.normal);
        const float tolerance = std::max(1e-4F * std::abs(reach), 1e-6F);
        if (reach - face.distance <= tolerance)
        {
            result.status = EpaStatus::CONVERGED;
            break;
        }
        if (polytope.vertex_count >= MAXIMUM_EPA_VERTICES)
        {
            result.status = EpaStatus::CAPACITY_REACHED;
            break;
        }
        const auto added = static_cast<std::uint16_t>(polytope.vertex_count);
        polytope.vertices[polytope.vertex_count++] = point;

        // The faces the new point sees go: the expanded one always; the others clearly in front of it (so that faces it is
        // almost in the plane of do not make the visible region ragged) when an edge joins them to the region. A face
        // seeing the point across faces that do not (tolerances) made a second hole, and the faces made around both broke
        // the polytope: its nearest face fell behind the origin. The region's edges seen once form the horizon.
        const float visibility = 1e-5F * std::max(1.0F, std::abs(reach));
        std::array<bool, MAXIMUM_EPA_FACES> region{};
        region[nearest] = true;
        for (bool grown = true; grown;)
        {
            grown = false;
            for (std::uint32_t index = 0; index < polytope.face_count; ++index)
            {
                const epa_detail::Face& candidate = polytope.faces[index];
                if (region[index] || !candidate.alive || dot(candidate.normal, point.difference - polytope.vertices[candidate.vertex[0]].difference) <= visibility)
                {
                    continue;
                }
                for (std::uint32_t other = 0; other < polytope.face_count; ++other)
                {
                    if (region[other] && epa_detail::share_edge(candidate, polytope.faces[other]))
                    {
                        region[index] = true;
                        grown = true;
                        break;
                    }
                }
            }
        }
        std::uint32_t edge_count = 0;
        for (std::uint32_t index = 0; index < polytope.face_count; ++index)
        {
            epa_detail::Face& visible = polytope.faces[index];
            if (!region[index])
            {
                continue;
            }
            visible.alive = false;
            for (std::uint32_t corner = 0; corner < 3; ++corner)
            {
                const std::uint16_t from = visible.vertex[corner];
                const std::uint16_t to = visible.vertex[(corner + 1) % 3];
                bool shared = false;
                for (std::uint32_t other = 0; other < edge_count; ++other)
                {
                    if (edges[other].first == to && edges[other].second == from)
                    {
                        edges[other] = edges[--edge_count];
                        shared = true;
                        break;
                    }
                }
                if (!shared && edge_count < edges.size())
                {
                    edges[edge_count++] = {from, to};
                }
            }
        }
        bool stored = true;
        for (std::uint32_t index = 0; index < edge_count && stored; ++index)
        {
            stored = polytope.add_face(edges[index].first, edges[index].second, added);
        }
        nearest = polytope.nearest();
        if (!stored)
        {
            result.status = EpaStatus::CAPACITY_REACHED;
            break;
        }
        if (nearest >= MAXIMUM_EPA_FACES || polytope.faces[nearest].distance < best.distance - tolerance)
        {
            break;
        }
        keep_best();
    }
    if (!best.alive)
    {
        result.status = EpaStatus::DEGENERATE;
        result.point_first = start.point_first;
        result.point_second = start.point_second;
        return result;
    }

    // The depth from the origin: from a moved point, the face's distance plus the shift along its normal (exact when the
    // face nearest the moved point is the origin's, a face resting on a face; within twice the shift otherwise).
    const float distance = shifted ? best.distance + dot(best.normal, shift) : best.distance;

    // The cores' deepest points: the support points' barycentric combination at the projection of the point EPA measured
    // from onto the best face. Outside the face, a flat side of the difference split into coplanar faces (ties choose any;
    // the weights extrapolate exactly there) or a thin face on a curved side (they extrapolate rounding: a cone's deepest
    // point came 1.4 m from a contact 2 cm deep): a face in the best one's plane, within EPA's tolerance, holding its own
    // projection gives the points; without one, the best face's closest point does.
    const auto within = [](const std::array<float, 3>& candidate) {
        return std::ranges::all_of(candidate, [](float weight) { return weight >= -EPA_WEIGHT_TOLERANCE && weight <= 1.0F + EPA_WEIGHT_TOLERANCE; });
    };
    std::array<float, 3> weights = epa_detail::barycentric(best.normal * best.distance, best_corners[0].difference, best_corners[1].difference,
                                                           best_corners[2].difference);
    if (!within(weights))
    {
        const float tolerance = std::max(1e-4F * std::abs(best.distance), 1e-6F);
        for (std::uint32_t index = 0; index < polytope.face_count; ++index)
        {
            const epa_detail::Face& face = polytope.faces[index];
            if (!face.alive || dot(face.normal, best.normal) < EPA_COPLANAR_COSINE || std::abs(face.distance - best.distance) > tolerance)
            {
                continue;
            }
            const std::array<SupportPoint, 3> corners{polytope.vertices[face.vertex[0]], polytope.vertices[face.vertex[1]], polytope.vertices[face.vertex[2]]};
            const std::array<float, 3> candidate =
                epa_detail::barycentric(face.normal * face.distance, corners[0].difference, corners[1].difference, corners[2].difference);
            if (within(candidate))
            {
                weights = candidate;
                best_corners = corners;
                break;
            }
        }
        if (!within(weights))
        {
            weights = epa_detail::closest_weights(best.normal * best.distance, best_corners[0].difference, best_corners[1].difference,
                                                  best_corners[2].difference);
        }
    }
    result.normal = best.normal;
    result.depth = std::max(distance, 0.0F);
    result.point_first = best_corners[0].first * weights[0] + best_corners[1].first * weights[1] + best_corners[2].first * weights[2];
    result.point_second = best_corners[0].second * weights[0] + best_corners[1].second * weights[1] + best_corners[2].second * weights[2];
    return result;
}

} // namespace gfx::physics
