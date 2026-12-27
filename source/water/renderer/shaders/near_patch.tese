#version 460
// A vertex of the near water: the surface's height there, and the wind's waves.
#extension GL_GOOGLE_include_directive : require
#include "near_wind.glsl"

layout(quads, fractional_even_spacing, ccw) in;
layout(location = 0) in vec2 patch_corner[];
layout(location = 0) out vec3 world_position;
layout(location = 1) out float cuts_a_side; // (for near_mesh_window.frag)

void main()
{
    const vec2 at = mix(patch_corner[0], patch_corner[3], gl_TessCoord.xy);
    const vec4 base = sample_level(FRAME.base_images.z, LINEAR_CLAMPED, base_uv(at), 0.0);
    const float share = inside_window(at, 2.0);
    const float height = sample_level(FRAME.near_images.x, LINEAR_CLAMPED, window_uv(at), 0.0).x
                         + share * wind_at_level(at, wind_scale(base.x - base.y), 1.0).height;
    world_position = vec3(at.x, height, at.y);
    cuts_a_side = max(gl_TessLevelInner[0], gl_TessLevelInner[1]);
    gl_Position = FRAME.view_projection * vec4(world_position, 1.0);
    gl_Position.z *= 1.0 + push.f; // (its lines: nearer by that share, over the triangles themselves; reversed depth)
}
