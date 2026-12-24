#version 460
// A particle: a soft disc, yellow-hot when born, orange, then dark red; added to the HDR color.
layout(location = 0) in vec2 corner;
layout(location = 1) in float age;

layout(location = 0) out vec4 color;

void main()
{
    const float distance_squared = dot(corner, corner);
    if (distance_squared > 1.0 || age > 1.0)
    {
        discard;
    }
    const float falloff = (1.0 - distance_squared) * (1.0 - distance_squared);
    const vec3 hot = mix(vec3(3.0, 2.1, 0.9), vec3(2.6, 0.7, 0.12), smoothstep(0.0, 0.3, age));
    const vec3 heat = mix(hot, vec3(0.5, 0.05, 0.02), smoothstep(0.4, 1.0, age));
    color = vec4(heat * falloff * 0.25, 0.0);
}
