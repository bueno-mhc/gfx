// The sky (render-design.md A27), operation by operation as gfx.renderer:atmosphere computes it on the CPU (in double precision
// there): Hillaire's atmosphere ("A Scalable and Production Ready Sky and Atmosphere Rendering Technique", 2020) with Bruneton's
// parameterization of the transmittance table. Distances in kilometers from the planet's center, coefficients per kilometer.
// Tables are read with texelFetch and interpolated by hand (bilinear between entries, the entry i of n at i / (n − 1)), as the
// CPU reads its own. Include gfx/renderer/scene.glsl first.
#ifndef GFX_RENDERER_ATMOSPHERE_GLSL
#define GFX_RENDERER_ATMOSPHERE_GLSL

struct AtmosphereMedium
{
    vec3 rayleigh_scattering;
    vec3 mie_scattering;
    vec3 scattering;
    vec3 extinction;
};

// The medium `altitude` km above the ground.
AtmosphereMedium atmosphere_medium(GfxRendererAtmosphere atmosphere, float altitude)
{
    const float rayleigh = exp(-max(altitude, 0.0) / atmosphere.rayleigh_scale_height);
    const float mie = exp(-max(altitude, 0.0) / atmosphere.mie_scale_height);
    const float ozone = max(0.0, 1.0 - abs(altitude - atmosphere.ozone_center) / atmosphere.ozone_half_width);
    AtmosphereMedium medium;
    medium.rayleigh_scattering = atmosphere.rayleigh_scattering * rayleigh;
    medium.mie_scattering = atmosphere.mie_scattering * mie;
    medium.scattering = medium.rayleigh_scattering + medium.mie_scattering;
    medium.extinction = medium.scattering + atmosphere.mie_absorption * mie + atmosphere.ozone_absorption * ozone;
    return medium;
}

// The distance from radius `radius` along zenith cosine `mu` to the sphere of radius `sphere` (far side from inside, near side
// from outside), negative when the ray misses it.
float atmosphere_distance_to_sphere(float radius, float mu, float sphere)
{
    const float discriminant = radius * radius * (mu * mu - 1.0) + sphere * sphere;
    if (discriminant < 0.0)
    {
        return -1.0;
    }
    const float root = sqrt(discriminant);
    if (radius <= sphere)
    {
        return -radius * mu + root;
    }
    const float nearest_hit = -radius * mu - root;
    return nearest_hit >= 0.0 ? nearest_hit : -1.0;
}

bool atmosphere_meets_ground(GfxRendererAtmosphere atmosphere, float radius, float mu)
{
    return mu < 0.0 && radius * radius * (mu * mu - 1.0) + atmosphere.bottom_radius * atmosphere.bottom_radius >= 0.0;
}

// The transmittance table's (radius, mu) at the unit coordinates of an entry (x for mu, y for the radius).
vec2 atmosphere_transmittance_parameters(GfxRendererAtmosphere atmosphere, float x, float y)
{
    const float horizon = sqrt(atmosphere.top_radius * atmosphere.top_radius - atmosphere.bottom_radius * atmosphere.bottom_radius);
    const float rho = horizon * y;
    const float radius = sqrt(rho * rho + atmosphere.bottom_radius * atmosphere.bottom_radius);
    const float nearest = atmosphere.top_radius - radius;
    const float farthest = rho + horizon;
    const float distance = nearest + x * (farthest - nearest);
    const float mu = distance == 0.0 ? 1.0 : (horizon * horizon - rho * rho - distance * distance) / (2.0 * radius * distance);
    return vec2(radius, clamp(mu, -1.0, 1.0));
}

// The unit coordinates of (radius, mu) in the transmittance table.
vec2 atmosphere_transmittance_coordinates(GfxRendererAtmosphere atmosphere, float radius, float mu)
{
    const float horizon = sqrt(atmosphere.top_radius * atmosphere.top_radius - atmosphere.bottom_radius * atmosphere.bottom_radius);
    const float rho = sqrt(max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const float discriminant = radius * radius * (mu * mu - 1.0) + atmosphere.top_radius * atmosphere.top_radius;
    const float distance = max(-radius * mu + sqrt(max(discriminant, 0.0)), 0.0);
    const float nearest = atmosphere.top_radius - radius;
    const float farthest = rho + horizon;
    const float x = farthest > nearest ? (distance - nearest) / (farthest - nearest) : 0.0;
    return vec2(clamp(x, 0.0, 1.0), clamp(rho / horizon, 0.0, 1.0));
}

// The table `table` (an image of `size` entries) at unit coordinates `unit`, bilinear between entries.
vec3 atmosphere_table(uint table, uvec2 size, vec2 unit)
{
    const vec2 position = clamp(unit, vec2(0.0), vec2(1.0)) * vec2(size - 1u);
    const uvec2 first = min(uvec2(position), size - 2u);
    const vec2 fraction = position - vec2(first);
    const vec3 a00 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(first), 0).rgb;
    const vec3 a10 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(first) + ivec2(1, 0), 0).rgb;
    const vec3 a01 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(first) + ivec2(0, 1), 0).rgb;
    const vec3 a11 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(first) + ivec2(1, 1), 0).rgb;
    return mix(mix(a00, a10, fraction.x), mix(a01, a11, fraction.x), fraction.y);
}

// The transmittance from radius `radius` along zenith cosine `mu` to the top of the atmosphere.
vec3 atmosphere_transmittance(GfxRendererAtmosphere atmosphere, uint table, float radius, float mu)
{
    return atmosphere_table(table, uvec2(RENDERER_TRANSMITTANCE_WIDTH, RENDERER_TRANSMITTANCE_HEIGHT),
                            atmosphere_transmittance_coordinates(atmosphere, radius, mu));
}

// The transmittance table's entry: RENDERER_TRANSMITTANCE_STEPS midpoint steps to the top (the ground ignored).
vec3 atmosphere_integrate_transmittance(GfxRendererAtmosphere atmosphere, float radius, float mu)
{
    const float total = max(atmosphere_distance_to_sphere(radius, mu, atmosphere.top_radius), 0.0);
    const float step_length = total / float(RENDERER_TRANSMITTANCE_STEPS);
    vec3 depth = vec3(0.0);
    for (uint index = 0u; index < RENDERER_TRANSMITTANCE_STEPS; ++index)
    {
        const float distance = (float(index) + 0.5) * step_length;
        const float at = sqrt(radius * radius + distance * distance + 2.0 * radius * mu * distance);
        depth += atmosphere_medium(atmosphere, at - atmosphere.bottom_radius).extinction * step_length;
    }
    return exp(-depth);
}

// The radius of the multiple-scattering table's row at unit coordinate `y`.
float atmosphere_multiple_scattering_radius(GfxRendererAtmosphere atmosphere, float y)
{
    return atmosphere.bottom_radius + RENDERER_PLANET_RADIUS_OFFSET + y * (atmosphere.top_radius - atmosphere.bottom_radius - RENDERER_PLANET_RADIUS_OFFSET);
}

// Ψ (Hillaire's multiple-scattering transfer) looked up at radius `radius` for a sun at zenith cosine `sun_mu`.
vec3 atmosphere_multiple_scattering(GfxRendererAtmosphere atmosphere, uint table, float radius, float sun_mu)
{
    const float y = (radius - atmosphere.bottom_radius - RENDERER_PLANET_RADIUS_OFFSET) /
                    (atmosphere.top_radius - atmosphere.bottom_radius - RENDERER_PLANET_RADIUS_OFFSET);
    return atmosphere_table(table, uvec2(RENDERER_MULTIPLE_SCATTERING_SIZE), vec2(0.5 * (sun_mu + 1.0), y));
}

// The light a segment adds, integrated over it: (S − S·Tₛ) / σₜ.
vec3 atmosphere_segment(vec3 source, vec3 extinction, vec3 segment_transmittance)
{
    return (source - source * segment_transmittance) / extinction;
}

// Ψ at radius `radius` for a sun at zenith cosine `sun_mu`: second-order light over RENDERER_MULTIPLE_SCATTERING_DIRECTIONS
// directions (an isotropic phase; the ground lit by the sun) divided by 1 − the transfer of every further order.
vec3 atmosphere_compute_multiple_scattering(GfxRendererAtmosphere atmosphere, uint transmittance_table, float radius, float sun_mu)
{
    const vec3 position = vec3(0.0, radius, 0.0);
    const vec3 sun = vec3(sqrt(max(1.0 - sun_mu * sun_mu, 0.0)), sun_mu, 0.0);
    const uint side = RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE;
    vec3 second_order = vec3(0.0);
    vec3 transfer = vec3(0.0);
    for (uint index = 0u; index < RENDERER_MULTIPLE_SCATTERING_DIRECTIONS; ++index)
    {
        const float theta = 2.0 * RENDERER_PI * (float(index % side) + 0.5) / float(side);
        const float cos_phi = 1.0 - 2.0 * (float(index / side) + 0.5) / float(side);
        const float sin_phi = sqrt(max(1.0 - cos_phi * cos_phi, 0.0));
        const vec3 direction = vec3(cos(theta) * sin_phi, cos_phi, sin(theta) * sin_phi);
        const float mu = direction.y;
        const bool ground = atmosphere_meets_ground(atmosphere, radius, mu);
        const float total = max(atmosphere_distance_to_sphere(radius, mu, ground ? atmosphere.bottom_radius : atmosphere.top_radius), 0.0);
        const float step_length = total / float(RENDERER_MULTIPLE_SCATTERING_STEPS);
        vec3 throughput = vec3(1.0);
        vec3 light = vec3(0.0);
        vec3 scattered = vec3(0.0);
        for (uint sample_index = 0u; sample_index < RENDERER_MULTIPLE_SCATTERING_STEPS; ++sample_index)
        {
            const float distance = (float(sample_index) + 0.5) * step_length;
            const vec3 point = position + direction * distance;
            const float at = length(point);
            const AtmosphereMedium medium = atmosphere_medium(atmosphere, at - atmosphere.bottom_radius);
            const float point_sun_mu = dot(point, sun) / at;
            const float lit = atmosphere_meets_ground(atmosphere, at, point_sun_mu) ? 0.0 : 1.0;
            const vec3 sunlight = atmosphere_transmittance(atmosphere, transmittance_table, at, point_sun_mu) * (lit / (4.0 * RENDERER_PI));
            const vec3 segment = exp(-medium.extinction * step_length);
            light += throughput * atmosphere_segment(sunlight * medium.scattering, medium.extinction, segment);
            scattered += throughput * atmosphere_segment(medium.scattering, medium.extinction, segment);
            throughput *= segment;
        }
        if (ground)
        {
            const vec3 point = position + direction * total;
            const float ground_sun_mu = dot(point, sun) / length(point);
            const vec3 sunlight = atmosphere_transmittance(atmosphere, transmittance_table, atmosphere.bottom_radius, ground_sun_mu);
            light += throughput * sunlight * atmosphere.ground_albedo * (max(ground_sun_mu, 0.0) / RENDERER_PI);
        }
        second_order += light;
        transfer += scattered;
    }
    const float count = float(RENDERER_MULTIPLE_SCATTERING_DIRECTIONS);
    return (second_order / count) / (1.0 - transfer / count);
}

float atmosphere_rayleigh_phase(float cosine)
{
    return 3.0 / (16.0 * RENDERER_PI) * (1.0 + cosine * cosine);
}

float atmosphere_mie_phase(float g, float cosine)
{
    const float factor = 3.0 / (8.0 * RENDERER_PI) * (1.0 - g * g) / (2.0 + g * g);
    const float denominator = 1.0 + g * g - 2.0 * g * cosine;
    return factor * (1.0 + cosine * cosine) / (denominator * sqrt(denominator));
}

// The light the air scatters toward `position` (km from the planet's center) along `direction` (unit; toward the camera along
// −direction) up to `maximum_distance` km, the top or the ground, for a sun of illuminance 1 toward `sun`, in `steps` steps; the
// transmittance along the way in `path_transmittance`.
// Advances `light` and `throughput` (the march so far) along the ray from `position` along `direction` over [start, end] km,
// clipped to where the ray leaves the air, in `steps` midpoint steps, for a sun of illuminance 1 toward `sun`.
void atmosphere_advance_scattering(GfxRendererAtmosphere atmosphere, uint transmittance_table, uint multiple_scattering_table, vec3 position,
                                   vec3 direction, vec3 sun, float start, float end, uint steps, inout vec3 light, inout vec3 throughput)
{
    const float radius = length(position);
    const float mu = dot(position, direction) / radius;
    const bool ground = atmosphere_meets_ground(atmosphere, radius, mu);
    const float boundary = max(atmosphere_distance_to_sphere(radius, mu, ground ? atmosphere.bottom_radius : atmosphere.top_radius), 0.0);
    const float first = min(start, boundary);
    const float step_length = (min(end, boundary) - first) / float(steps);
    const float cosine = dot(direction, sun);
    const float rayleigh = atmosphere_rayleigh_phase(cosine);
    const float mie = atmosphere_mie_phase(atmosphere.mie_anisotropy, cosine);
    for (uint sample_index = 0u; sample_index < steps; ++sample_index)
    {
        const float distance = first + (float(sample_index) + 0.5) * step_length;
        const vec3 point = position + direction * distance;
        const float at = length(point);
        const AtmosphereMedium medium = atmosphere_medium(atmosphere, at - atmosphere.bottom_radius);
        const float point_sun_mu = dot(point, sun) / at;
        const float lit = atmosphere_meets_ground(atmosphere, at, point_sun_mu) ? 0.0 : 1.0;
        const vec3 sunlight = atmosphere_transmittance(atmosphere, transmittance_table, at, point_sun_mu) * lit;
        const vec3 single = sunlight * (medium.rayleigh_scattering * rayleigh + medium.mie_scattering * mie);
        const vec3 multiple = atmosphere_multiple_scattering(atmosphere, multiple_scattering_table, at, point_sun_mu) * medium.scattering *
                              atmosphere.multiple_scattering_factor;
        const vec3 segment = exp(-medium.extinction * step_length);
        light += throughput * atmosphere_segment(single + multiple, medium.extinction, segment);
        throughput *= segment;
    }
}

// Light scattered toward `position` along `direction` up to `maximum_distance` km (or the top or the ground) in `steps` steps, for
// a sun of illuminance 1 toward `sun`; the transmittance along the way in `path_transmittance`.
vec3 atmosphere_scattered_light(GfxRendererAtmosphere atmosphere, uint transmittance_table, uint multiple_scattering_table, vec3 position, vec3 direction,
                                vec3 sun, float maximum_distance, uint steps, out vec3 path_transmittance)
{
    vec3 light = vec3(0.0);
    path_transmittance = vec3(1.0);
    atmosphere_advance_scattering(atmosphere, transmittance_table, multiple_scattering_table, position, direction, sun, 0.0, maximum_distance, steps,
                                  light, path_transmittance);
    return light;
}

// The sky-view table's (zenith angle, azimuth from the sun) at unit coordinates, for a camera at radius `radius`.
vec2 atmosphere_sky_view_parameters(GfxRendererAtmosphere atmosphere, float radius, vec2 unit)
{
    const float horizon = sqrt(max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const float beta = acos(clamp(horizon / radius, -1.0, 1.0));
    const float zenith_horizon = RENDERER_PI - beta;
    float zenith;
    if (unit.y < 0.5)
    {
        float coordinate = 1.0 - 2.0 * unit.y;
        coordinate = 1.0 - coordinate * coordinate;
        zenith = zenith_horizon * coordinate;
    }
    else
    {
        float coordinate = 2.0 * unit.y - 1.0;
        coordinate *= coordinate;
        zenith = zenith_horizon + beta * coordinate;
    }
    return vec2(zenith, unit.x * unit.x * RENDERER_PI);
}

// The unit coordinates of (zenith angle, azimuth from the sun) in the sky-view table.
vec2 atmosphere_sky_view_coordinates(GfxRendererAtmosphere atmosphere, float radius, float zenith, float azimuth)
{
    const float horizon = sqrt(max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const float beta = acos(clamp(horizon / radius, -1.0, 1.0));
    const float zenith_horizon = RENDERER_PI - beta;
    float y;
    if (zenith < zenith_horizon)
    {
        y = 0.5 * (1.0 - sqrt(max(1.0 - zenith / zenith_horizon, 0.0)));
    }
    else
    {
        y = 0.5 + 0.5 * sqrt(max((zenith - zenith_horizon) / beta, 0.0));
    }
    return vec2(sqrt(clamp(azimuth / RENDERER_PI, 0.0, 1.0)), clamp(y, 0.0, 1.0));
}

// The view depth (km) of aerial perspective slice `slice` (0.5: the first slice's center).
float atmosphere_aerial_perspective_depth(float slice)
{
    const float unit = slice / float(RENDERER_AERIAL_PERSPECTIVE_SLICES);
    return unit * unit * RENDERER_AERIAL_PERSPECTIVE_DEPTH;
}

// The environment's radiance toward `direction` from `position` per unit of sun illuminance toward `sun`: the air's light and,
// where the ray meets the ground, the ground lit by the sun (Lambert, the ground albedo) dimmed by the air between.
vec3 atmosphere_environment_radiance(GfxRendererAtmosphere atmosphere, uint transmittance_table, uint multiple_scattering_table, vec3 position,
                                     vec3 direction, vec3 sun)
{
    vec3 path;
    vec3 light = atmosphere_scattered_light(atmosphere, transmittance_table, multiple_scattering_table, position, direction, sun, 3.0e38,
                                            RENDERER_SKY_VIEW_STEPS, path);
    const float radius = length(position);
    const float mu = dot(position, direction) / radius;
    if (atmosphere_meets_ground(atmosphere, radius, mu))
    {
        const vec3 point = position + direction * max(atmosphere_distance_to_sphere(radius, mu, atmosphere.bottom_radius), 0.0);
        const float ground_sun_mu = dot(point, sun) / length(point);
        const vec3 sunlight = atmosphere_transmittance(atmosphere, transmittance_table, atmosphere.bottom_radius, ground_sun_mu);
        light += path * sunlight * atmosphere.ground_albedo * (max(ground_sun_mu, 0.0) / RENDERER_PI);
    }
    return light;
}


// The planet position (km from its center) of `point` (meters, relative to the frame's origin), from the camera's: the view's
// planet camera plus the offset from the camera, the camera kept above the ground.
vec3 atmosphere_planet_position(vec3 planet_camera, vec3 camera, vec3 point)
{
    return planet_camera + (point - camera) * 0.001;
}

// The sky-view table `table` toward `direction` from `planet_camera` (its "up"), for a sun toward `sun`.
vec3 atmosphere_sky_view(GfxRendererAtmosphere atmosphere, uint table, vec3 planet_camera, vec3 direction, vec3 sun)
{
    const float radius = length(planet_camera);
    const vec3 up = planet_camera / radius;
    const float zenith = acos(clamp(dot(direction, up), -1.0, 1.0));
    const vec3 direction_flat = direction - up * dot(direction, up);
    const vec3 sun_flat = sun - up * dot(sun, up);
    const float flat_lengths = length(direction_flat) * length(sun_flat);
    const float azimuth = flat_lengths > 1.0e-6 ? acos(clamp(dot(direction_flat, sun_flat) / flat_lengths, -1.0, 1.0)) : 0.0;
    return atmosphere_table(table, uvec2(RENDERER_SKY_VIEW_WIDTH, RENDERER_SKY_VIEW_HEIGHT), atmosphere_sky_view_coordinates(atmosphere, radius, zenith, azimuth));
}

#endif
