#version 460
// The light under the near water: a grid of rays bent by the surface down to the bed, a row of it per instance. Each triangle
// arrives larger or smaller than it left: that is how bright it is there. Drawn where its rays would come from through flat water,
// so that what is under the water finds its light straight up along them.
#extension GL_GOOGLE_include_directive : require
#include "near_wind.glsl"

layout(location = 0) out vec2 left_at;
layout(location = 1) out vec2 arrived_at;

const float WATER_OVER_AIR = 1.0 / 1.333;
const float DEEPEST = 3.5; // m: deeper, the light has spread

void main()
{
    // push: a the cells of a side.
    const uvec2 corner = uvec2(gl_InstanceIndex + (gl_VertexIndex & 1u), gl_VertexIndex >> 1u);
    const vec2 at = FRAME.window.xy + vec2(corner.y, corner.x) / float(push.a) * FRAME.window.z;
    const vec2 uv = window_uv(at);
    const vec4 base = sample_level(FRAME.base_images.z, LINEAR_CLAMPED, base_uv(at), 0.0);
    const float depth = clamp(base.x - base.y, 0.0, DEEPEST);
    const Wind wind = wind_at_level(at, wind_scale(depth), 1.0);
    const vec2 slope = sample_level(FRAME.near_images.y, DETAIL_CLAMPED, uv, 1.0).xy + wind.slope;
    const vec3 normal = normalize(vec3(-slope.x, 1.0, -slope.y));
    const vec3 bent = refract(-FRAME.light.xyz, normal, WATER_OVER_AIR);
    const vec2 aside = (bent.xz / min(bent.y, -0.2) - FRAME.refracted.xz / FRAME.refracted.y) * -depth;
    left_at = at;
    arrived_at = at + aside;
    gl_Position = vec4(window_uv(arrived_at) * 2.0 - 1.0, 0.5, 1.0);
}
