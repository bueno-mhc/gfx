// The wind's waves where a pass needs them: the repeating tile (near_waves.comp) twice, the second time turned and smaller, so
// that no repeat shows, both carried by the water.
#ifndef NEAR_WIND_GLSL
#define NEAR_WIND_GLSL

#include "near_frame.glsl"

const vec2 WIND_TURN = vec2(0.7986, 0.6018); // the second layer's turn (cosine, sine)
const float WIND_SECOND = 0.45;              // and its share

struct Wind
{
    float height;
    vec2 slope;
    float variance; // of the slopes the mips no longer show
};

// How high the wind's waves are over so deep a water.
float wind_scale(float depth)
{
    return FRAME.waves.x * smoothstep(0.0, 0.45, depth);
}

Wind wind_from(vec4 first, vec4 second, float scale)
{
    Wind wind;
    const float smaller = FRAME.waves.z;
    wind.height = scale * (first.x + WIND_SECOND * second.x / smaller);
    const vec2 turned = vec2(WIND_TURN.x * second.y + WIND_TURN.y * second.z, -WIND_TURN.y * second.y + WIND_TURN.x * second.z);
    wind.slope = scale * (first.yz + WIND_SECOND * turned);
    wind.variance = scale * scale * (max(first.w - dot(first.yz, first.yz), 0.0) + WIND_SECOND * WIND_SECOND * max(second.w - dot(second.yz, second.yz), 0.0));
    return wind;
}

vec2 wind_first_uv(vec2 at)
{
    return at / FRAME.waves.y;
}

vec2 wind_second_uv(vec2 at)
{
    return vec2(WIND_TURN.x * at.x - WIND_TURN.y * at.y, WIND_TURN.y * at.x + WIND_TURN.x * at.y) * FRAME.waves.z / FRAME.waves.y + 0.37;
}

// At a mip level (vertices, compute).
Wind wind_at_level(vec2 at, float scale, float level)
{
    return wind_from(sample_level(FRAME.near_images.z, WAVES_REPEATED, wind_first_uv(at), level), sample_level(FRAME.near_images.z, WAVES_REPEATED, wind_second_uv(at), level), scale);
}

#endif
