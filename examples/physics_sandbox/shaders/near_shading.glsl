// How the water looks, near (near_patch.frag) and far (near_far.frag): what is under it seen through it, bent and tinted by the
// way through, lit by the caustics; what it mirrors, the solids found on the screen or the sky, more at a slant; the sun's glitter,
// as wide as the slopes that are too small to see; foam.
#ifndef NEAR_SHADING_GLSL
#define NEAR_SHADING_GLSL

#include "near_wind.glsl"
#include "near_sky.glsl"
#include "near_target.glsl"

const vec3 TAKEN = vec3(0.62, 0.155, 0.115);      // of the light by a meter of water,
const vec3 SCATTERED = vec3(0.012, 0.118, 0.128); // and what deep water gives back
const float WATER_OVER_AIR = 1.0 / 1.333;
const int MIRROR_STEPS = 22;

struct Surface
{
    vec3 position;
    vec2 slope;     // with the waves on it
    float variance; // of the slopes too small to see
    vec2 velocity;
    float foam;     // 0 none, 1 thick
    float whole;    // 1: water covers the pixel
};

// The distance ahead (along the view's axis) of a stored depth.
float ahead_of(float depth)
{
    return FRAME.refracted.w / max(depth, 1.0e-7);
}

float solid_depth(vec2 uv)
{
    return texelFetch(near_textures[FRAME.behind.y], ivec2(clamp(uv, vec2(0.0), vec2(0.9999)) * FRAME.target.xy), 0).r;
}

vec3 solid_color(vec2 uv)
{
    return from_target(sample_level(FRAME.behind.x, LINEAR_CLAMPED, uv, 0.0).rgb);
}

vec3 from_clip(vec4 clip)
{
    return vec3(0.5 * clip.xy / clip.w + 0.5, clip.w);
}

vec3 on_screen(vec3 position)
{
    return from_clip(FRAME.view_projection * vec4(position, 1.0));
}

// Bubbles: how near the edge between two of them a place is (1 on it, 0 in a bubble's middle).
float bubble_edges(vec2 at)
{
    const vec2 cell = floor(at);
    const vec2 part = at - cell;
    float nearest = 8.0;
    float second = 8.0;
    for (int z = -1; z <= 1; ++z)
    {
        for (int x = -1; x <= 1; ++x)
        {
            const vec2 other = vec2(x, z);
            const float turn = sky_hash(cell + other);
            const vec2 apart = other + vec2(turn, fract(turn * 57.31)) - part;
            const float away = dot(apart, apart);
            second = min(second, max(away, nearest));
            nearest = min(nearest, away);
        }
    }
    return 1.0 - clamp(1.8 * (sqrt(second) - sqrt(nearest)), 0.0, 1.0);
}

// Threads around bubbles of two sizes, thicker here than there.
float foam_noise(vec2 at)
{
    const vec2 bent = at + 0.10 * vec2(sky_noise(at * 3.1), sky_noise(at * 3.1 + 17.0));
    const float patches = sky_noise(at * 1.7 + 5.0);
    return 0.42 * bubble_edges(bent * 5.5) + 0.28 * bubble_edges(bent * 14.0 + 9.0) + 0.30 * patches;
}

// Two copies of a pattern carried by the water, that start over in turn, each faded while it does.
float carried_foam(vec2 at, vec2 velocity)
{
    const float period = 1.6;
    const float first = fract(FRAME.eye.w / period);
    const float second = fract(FRAME.eye.w / period + 0.5);
    return mix(foam_noise(at - velocity * first * period), foam_noise(at - velocity * second * period + 5.3), abs(2.0 * first - 1.0));
}

// The solids a mirrored ray meets on the screen (w: 0 none).
vec4 mirrored_solid(vec3 from, vec3 toward, float dither)
{
    // (The ray in clip space, where it is straight too.)
    const vec4 start = FRAME.view_projection * vec4(from, 1.0);
    const vec4 along_ray = FRAME.view_projection * vec4(toward, 0.0);
    float length_so_far = 0.12;
    float before = 0.0;
    for (int index = 0; index < MIRROR_STEPS; ++index)
    {
        const float along = length_so_far * (1.0 + 0.22 * dither);
        const vec3 place = from_clip(start + along_ray * along);
        if (place.z <= FRAME.refracted.w || any(lessThan(place.xy, vec2(0.0))) || any(greaterThan(place.xy, vec2(1.0))))
        {
            return vec4(0.0);
        }
        const float solid = solid_depth(place.xy);
        const float past = place.z - ahead_of(solid);
        if (solid > 0.0 && past > 0.0)
        {
            // Between the last step and this one: halved a few times.
            float low = before;
            float high = along;
            for (int half_step = 0; half_step < 5; ++half_step)
            {
                const float middle = 0.5 * (low + high);
                const vec3 at = from_clip(start + along_ray * middle);
                if (at.z > ahead_of(solid_depth(at.xy)))
                {
                    high = middle;
                }
                else
                {
                    low = middle;
                }
            }
            const vec3 at = from_clip(start + along_ray * high);
            const float behind = at.z - ahead_of(solid_depth(at.xy));
            if (behind < 0.12 + 0.05 * high)
            {
                const vec2 from_edge = min(at.xy, 1.0 - at.xy);
                return vec4(solid_color(at.xy), smoothstep(0.0, 0.06, min(from_edge.x, from_edge.y)) * (1.0 - smoothstep(35.0, 60.0, high)));
            }
            // (Behind something in front of the ray: go on.)
        }
        before = along;
        length_so_far = length_so_far * 1.30 + 0.02;
    }
    return vec4(0.0);
}

vec3 shade(Surface surface)
{
    const vec2 pixel = gl_FragCoord.xy / FRAME.target.xy;
    const float here = ahead_of(gl_FragCoord.z);
    const vec3 from_eye = surface.position - FRAME.eye.xyz;
    const float distance_away = length(from_eye);
    const vec3 view = -from_eye / distance_away;
    vec3 normal = normalize(vec3(-surface.slope.x * FRAME.look.w, 1.0, -surface.slope.y * FRAME.look.w));
    // (Never facing away from the eye: the wave's other side would be hidden behind it.)
    normal = normalize(normal + view * max(0.03 - dot(normal, view), 0.0));
    const float facing = max(dot(normal, view), 0.0);
    const float rough = sqrt(max(surface.variance, 0.0)) * FRAME.look.w;

    // What is behind: along the view bent by the waves (what flat water would shift stays), unless that shows what is before.
    vec2 seen_at = pixel;
    float seen = solid_depth(pixel);
    const vec3 bent = refract(-view, normal, WATER_OVER_AIR);
    const vec3 flat_bent = refract(-view, vec3(0.0, 1.0, 0.0), WATER_OVER_AIR);
    const float straight_way = (seen > 0.0 ? ahead_of(seen) / here - 1.0 : 1.0) * distance_away;
    const float under = clamp(straight_way * max(view.y, 0.05), 0.0, 2.5);
    const vec3 shifted = on_screen(surface.position + (bent / max(-bent.y, 0.3) - flat_bent / max(-flat_bent.y, 0.3)) * under * FRAME.look.x);
    if (all(greaterThan(shifted.xy, vec2(0.0))) && all(lessThan(shifted.xy, vec2(1.0))))
    {
        // (What stands in front of the water, or out of it, is not under it.)
        const float other = solid_depth(shifted.xy);
        const vec4 other_place = FRAME.world_from_clip * vec4(shifted.xy * 2.0 - 1.0, max(other, 1.0e-6), 1.0);
        if (other > 0.0 && ahead_of(other) > here && other_place.y / other_place.w < surface.position.y + 0.01)
        {
            seen_at = shifted.xy;
            seen = other;
        }
    }
    vec3 ground = solid_color(seen_at);
    const float way = seen > 0.0 ? max(ahead_of(seen) / here - 1.0, 0.0) * distance_away : 60.0;
    const vec3 bed = surface.position - view * way; // (as if seen straight)
    const float below = max(surface.position.y - bed.y, 0.0);

    // The light down there: gathered and spread by the waves over it.
    const float near_share = inside_window(surface.position.xz, 2.5);
    if (near_share > 0.0 && FRAME.look.y > 0.0)
    {
        const vec2 from = bed.xz + FRAME.refracted.xz / FRAME.refracted.y * below;
        const float light = sample_level(FRAME.near_images.w, DETAIL_CLAMPED, window_uv(from), 0.55 + 0.5 * min(below, 3.0)).r;
        const float lit = near_share * inside_window(from, 1.0) * FRAME.look.y * smoothstep(0.0, 0.25, below) * exp(-0.25 * below);
        ground *= 1.0 + lit * (min(light, 4.0) - 1.0) * 0.7;
    }
    const vec3 through = exp(-TAKEN * (way + 0.6 * below));
    const float sun = max(FRAME.light.y, 0.0) * FRAME.light.w;
    // (A wave that leans toward the light lets some of it through its top.)
    const float glow = clamp(0.5 + 1.6 * dot(normal.xz, -FRAME.light.xz), 0.0, 1.5);
    const vec3 inside = SCATTERED * (0.55 + 0.75 * sun * (0.6 + 0.4 * glow));
    const vec3 seen_through = ground * through + inside * (1.0 - exp(-(TAKEN * 0.35 + 0.42) * way));

    // What it mirrors; less at a slant when it is rough (Bruneton).
    const float mirrored = 0.02 + 0.98 * pow(1.0 - facing, 5.0 * exp(-2.69 * rough)) / (1.0 + 22.7 * pow(rough, 1.5));
    vec3 toward = reflect(-view, normal);
    toward = normalize(vec3(toward.x, max(toward.y, 0.015), toward.z));
    vec3 sky = sky_toward(toward, rough);
    if (FRAME.look.z > 0.5 && mirrored > 0.03)
    {
        const float dither = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
        // (Far away the waves are finer than the pixels: a calmer ray, or what it meets would flicker from one to the next.)
        const vec3 calmer = normalize(mix(normal, vec3(0.0, 1.0, 0.0), 0.75 * smoothstep(6.0, 40.0, distance_away)));
        const vec3 ray = reflect(-view, calmer);
        const vec4 solid = mirrored_solid(surface.position + vec3(0.0, 0.01, 0.0), normalize(vec3(ray.x, max(ray.y, 0.015), ray.z)), dither);
        sky = mix(sky, solid.rgb, solid.a);
    }

    // The sun's glitter (GGX).
    const vec3 middle = normalize(view + FRAME.light.xyz);
    const float alpha = clamp(2.0 * surface.variance * FRAME.look.w * FRAME.look.w + 0.0016, 0.0016, 0.25);
    const float n_h = max(dot(normal, middle), 0.0);
    const float spread = n_h * n_h * (alpha - 1.0) + 1.0;
    const float slant = 0.02 + 0.98 * pow(1.0 - max(dot(view, middle), 0.0), 5.0);
    const float glitter = min(FRAME.light.w * 2.2 * slant * alpha / (3.14159 * spread * spread) * 0.25 / max(facing, 0.08), 6.0) * step(0.0, dot(normal, FRAME.light.xyz));

    vec3 color = mix(seen_through, sky, mirrored) + vec3(1.0, 0.94, 0.82) * glitter;

    // Foam: patches that thin out into threads as it goes.
    const float amount = clamp(surface.foam * FRAME.waves.w, 0.0, 0.88);
    if (amount > 0.01)
    {
        const float pattern = carried_foam(surface.position.xz, surface.velocity);
        const float covers = smoothstep(0.80 - 0.80 * amount, 1.05 - 0.55 * amount, pattern);
        const float lit = 0.34 + 0.62 * max(dot(normalize(normal + vec3(0.0, 0.5, 0.0)), FRAME.light.xyz), 0.0) * FRAME.light.w;
        color = mix(color, vec3(0.86, 0.93, 0.95) * lit * (0.82 + 0.25 * pattern), covers * (0.45 + 0.5 * amount));
    }
    // (A film goes over into the ground it lies on, or the two would fight for the pixels; foam stays.)
    const float film = smoothstep(0.0, 0.02, straight_way * max(view.y, 0.0));
    return mix(solid_color(pixel), color, surface.whole * max(film, amount));
}

#endif
