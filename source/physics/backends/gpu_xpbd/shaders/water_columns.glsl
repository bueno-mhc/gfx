// Where a line runs through a convex shape of the shape table (docs/water-design.md A6): along the vertical, the heights
// between which a collider stands in a column of water. Exact for spheres, capsules, cylinders, cones and the cores of boxes
// and hulls; a rounded box or hull counts with its faces moved out by its radius (its edges a little sharper than they are).
#ifndef GPU_XPBD_WATER_COLUMNS_GLSL
#define GPU_XPBD_WATER_COLUMNS_GLSL

#include "shape_table.glsl"

// The part of a line inside what it was clipped by: none when it ends before it begins.
struct LinePart
{
    float begin;
    float end;
};

LinePart whole_line()
{
    return LinePart(-1.0e30, 1.0e30);
}

LinePart no_line()
{
    return LinePart(1.0e30, -1.0e30);
}

bool is_empty(LinePart part)
{
    return part.begin > part.end;
}

// Both parts and what lies between them (a convex shape of several pieces).
LinePart joined(LinePart first, LinePart second)
{
    return LinePart(min(first.begin, second.begin), max(first.end, second.end));
}

// What is behind a plane (points p with dot(normal, p) <= reach).
void clip_plane(vec3 normal, float reach, vec3 origin, vec3 direction, inout LinePart part)
{
    const float along = dot(normal, direction);
    const float above = dot(normal, origin) - reach;
    if (abs(along) < 1.0e-6)
    {
        part = above > 0.0 ? no_line() : part;
        return;
    }
    const float at = -above / along;
    if (along > 0.0)
    {
        part.end = min(part.end, at);
    }
    else
    {
        part.begin = max(part.begin, at);
    }
}

// Where a t^2 + 2 b t + c <= 0, a not negative.
void clip_round(float a, float b, float c, inout LinePart part)
{
    if (a < 1.0e-10)
    {
        part = c > 0.0 ? no_line() : part;
        return;
    }
    const float inside = b * b - a * c;
    if (inside < 0.0)
    {
        part = no_line();
        return;
    }
    const float root = sqrt(inside);
    part.begin = max(part.begin, (-b - root) / a);
    part.end = min(part.end, (-b + root) / a);
}

LinePart sphere_part(vec3 center, float radius, vec3 origin, vec3 direction)
{
    LinePart part = whole_line();
    const vec3 from = origin - center;
    clip_round(1.0, dot(from, direction), dot(from, from) - radius * radius, part);
    return part;
}

// The part of a line (a point and a unit direction, in the shape's frame) inside a convex shape.
LinePart line_part(ConvexShape shape, vec3 origin, vec3 direction)
{
    if (shape.kind == SHAPE_SPHERE)
    {
        return sphere_part(vec3(0.0), shape.margin, origin, direction);
    }
    const vec3 up = vec3(0.0, 1.0, 0.0);
    LinePart part = whole_line();
    if (shape.kind == SHAPE_CAPSULE)
    {
        const float half_height = shape.size.x;
        clip_plane(up, half_height, origin, direction, part);
        clip_plane(-up, half_height, origin, direction, part);
        clip_round(dot(direction.xz, direction.xz), dot(origin.xz, direction.xz), dot(origin.xz, origin.xz) - shape.margin * shape.margin, part);
        part = is_empty(part) ? no_line() : part;
        part = joined(part, sphere_part(vec3(0.0, half_height, 0.0), shape.margin, origin, direction));
        return joined(part, sphere_part(vec3(0.0, -half_height, 0.0), shape.margin, origin, direction));
    }
    if (shape.kind == SHAPE_CYLINDER || shape.kind == SHAPE_CONE)
    {
        const float half_height = shape.size.x;
        const float radius = shape.size.y;
        clip_plane(up, half_height, origin, direction, part);
        clip_plane(-up, half_height, origin, direction, part);
        if (shape.kind == SHAPE_CYLINDER)
        {
            clip_round(dot(direction.xz, direction.xz), dot(origin.xz, direction.xz), dot(origin.xz, origin.xz) - radius * radius, part);
            return part;
        }
        // The cone's side: |(x, z)| <= slope * (its apex's height - y), below the apex.
        const float slope = radius / (2.0 * half_height);
        const float below = half_height - origin.y;
        const float a = dot(direction.xz, direction.xz) - slope * slope * direction.y * direction.y;
        const float b = dot(origin.xz, direction.xz) + slope * slope * below * direction.y;
        const float c = dot(origin.xz, origin.xz) - slope * slope * below * below;
        if (a > 1.0e-6)
        {
            clip_round(a, b, c, part);
        }
        else if (a >= -1.0e-6)
        {
            // Along its side: one crossing.
            if (abs(b) < 1.0e-10)
            {
                part = c > 0.0 ? no_line() : part;
            }
            else if (b > 0.0)
            {
                part.end = min(part.end, -c / (2.0 * b));
            }
            else
            {
                part.begin = max(part.begin, -c / (2.0 * b));
            }
        }
        else
        {
            // Steeper than its side: inside before the first crossing or after the second, whichever is below the apex.
            const float root = sqrt(max(b * b - a * c, 0.0));
            if (direction.y > 0.0)
            {
                part.end = min(part.end, (b - root) / -a);
            }
            else
            {
                part.begin = max(part.begin, (b + root) / -a);
            }
        }
        return part;
    }
    if (shape.kind == SHAPE_BOX)
    {
        for (uint axis = 0U; axis < 3U; ++axis)
        {
            const vec3 normal = vec3(axis == 0U ? 1.0 : 0.0, axis == 1U ? 1.0 : 0.0, axis == 2U ? 1.0 : 0.0);
            const float reach = dot(normal, shape.size) + shape.margin;
            clip_plane(normal, reach, origin, direction, part);
            clip_plane(-normal, reach, origin, direction, part);
        }
        return part;
    }
    if (shape.kind == SHAPE_HULL)
    {
        // Four faces at a time, their planes read together (one by one, each read waited for the clip before it). Clipping
        // an empty part leaves it empty.
        uint face = 0U;
        for (; face + 4U <= shape.face_count && !is_empty(part); face += 4U)
        {
            const uint first = 2U * (shape.first_face + face);
            const vec4 plane_0 = gpu_vectors[hull_faces].values[first];
            const vec4 plane_1 = gpu_vectors[hull_faces].values[first + 2U];
            const vec4 plane_2 = gpu_vectors[hull_faces].values[first + 4U];
            const vec4 plane_3 = gpu_vectors[hull_faces].values[first + 6U];
            clip_plane(plane_0.xyz, plane_0.w + shape.margin, origin, direction, part);
            clip_plane(plane_1.xyz, plane_1.w + shape.margin, origin, direction, part);
            clip_plane(plane_2.xyz, plane_2.w + shape.margin, origin, direction, part);
            clip_plane(plane_3.xyz, plane_3.w + shape.margin, origin, direction, part);
        }
        for (; face < shape.face_count && !is_empty(part); ++face)
        {
            const vec4 plane = gpu_vectors[hull_faces].values[2U * (shape.first_face + face)];
            clip_plane(plane.xyz, plane.w + shape.margin, origin, direction, part);
        }
        return part;
    }
    return no_line();
}

// The part of a line of the world (a point and a unit direction) inside a convex shape at a pose.
LinePart posed_line_part(ConvexShape shape, Pose pose, vec3 origin, vec3 direction)
{
    const vec4 back = conjugate_rotation(pose.orientation);
    return line_part(shape, rotate_vector(back, origin - pose.position), rotate_vector(back, direction));
}

// The heights between which the column of the world at (at.x, at.y: its z) is inside a convex shape at a pose: none when
// the first is above the second.
LinePart column_of(ConvexShape shape, Pose pose, vec2 at)
{
    const LinePart part = posed_line_part(shape, pose, vec3(at.x, pose.position.y, at.y), vec3(0.0, 1.0, 0.0));
    return LinePart(pose.position.y + part.begin, pose.position.y + part.end);
}

#endif
