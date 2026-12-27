#version 460
// How finely each patch is cut: every triangle's edge as long on the screen as asked, and the shorter the nearer the player
// whatever the camera shows, never finer than the surface's texels; patches no pixel shows, none. An edge's cut depends on the edge
// alone: its two patches agree, and no crack opens.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"

layout(vertices = 4) out;
layout(location = 0) in vec2 corner_at[];
layout(location = 0) out vec2 patch_corner[];

float height_at(vec2 at)
{
    return sample_level(FRAME.base_images.z, LINEAR_CLAMPED, base_uv(at), 0.0).x;
}

float cuts(vec3 first, vec3 second)
{
    const float away = max(distance(0.5 * (first + second), FRAME.cut_eye.xyz) - 0.25 * distance(first, second), 0.3);
    const float side = distance(first.xz, second.xz);
    const float finest = side * FRAME.window.w / FRAME.window.z;
    const float around = side * max(FRAME.player.z, FRAME.player.w / max(distance(0.5 * (first.xz + second.xz), FRAME.player.xy), 1.0));
    return clamp(max(distance(first, second) * FRAME.target.z / away / FRAME.target.w, FRAME.player.w > 0.0 ? around : 0.0), 1.0, min(finest, 64.0));
}

bool is_seen(vec2 low, vec2 high, float lowest, float highest)
{
    // Outside one of the view's planes with all eight corners: not seen.
    ivec4 out_of = ivec4(0);
    int behind = 0;
    for (int index = 0; index < 8; ++index)
    {
        const vec4 clip = FRAME.cut_projection * vec4((index & 1) != 0 ? high.x : low.x, (index & 2) != 0 ? highest : lowest, (index & 4) != 0 ? high.y : low.y, 1.0);
        out_of += ivec4(clip.x < -clip.w, clip.x > clip.w, clip.y < -clip.w, clip.y > clip.w);
        behind += clip.w <= 0.0 ? 1 : 0;
    }
    return behind < 8 && all(lessThan(out_of, ivec4(8)));
}

void main()
{
    patch_corner[gl_InvocationID] = corner_at[gl_InvocationID];
    if (gl_InvocationID != 0)
    {
        return;
    }
    vec3 corners[4];
    float lowest = 1.0e9;
    float highest = -1.0e9;
    for (int index = 0; index < 4; ++index)
    {
        const vec2 at = corner_at[index];
        const vec2 inside = mix(at, 0.5 * (corner_at[0] + corner_at[3]), 0.5);
        corners[index] = vec3(at.x, height_at(at), at.y);
        const float other = height_at(inside);
        lowest = min(lowest, min(corners[index].y, other));
        highest = max(highest, max(corners[index].y, other));
    }
    if (!is_seen(corner_at[0], corner_at[3], lowest - 0.4, highest + 0.4))
    {
        gl_TessLevelOuter[0] = 0.0;
        gl_TessLevelOuter[1] = 0.0;
        gl_TessLevelOuter[2] = 0.0;
        gl_TessLevelOuter[3] = 0.0;
        gl_TessLevelInner[0] = 0.0;
        gl_TessLevelInner[1] = 0.0;
        return;
    }
    gl_TessLevelOuter[0] = cuts(corners[0], corners[2]);
    gl_TessLevelOuter[1] = cuts(corners[0], corners[1]);
    gl_TessLevelOuter[2] = cuts(corners[1], corners[3]);
    gl_TessLevelOuter[3] = cuts(corners[2], corners[3]);
    gl_TessLevelInner[0] = max(gl_TessLevelOuter[1], gl_TessLevelOuter[3]);
    gl_TessLevelInner[1] = max(gl_TessLevelOuter[0], gl_TessLevelOuter[2]);
}
