// What a traced ray met (render-design.md R10c, R10d): the hit's surface read from the scene's records — its place, its geometric
// normal facing the ray, its material's factors and base color texture — and the shadowed light reaching it behind a shadow ray.
// Shared by the ray-traced reflections, the probe volumes' rays and the path tracer. Include after scene.glsl, shading.glsl,
// atmosphere.glsl and tracing.glsl.
#ifndef GFX_RENDERER_HIT_SHADING_GLSL
#define GFX_RENDERER_HIT_SHADING_GLSL

// A hit's surface.
struct HitSurface
{
    vec3 position;        // relative to the frame's origin
    vec3 normal;          // the geometric normal, facing the ray (ray origins leave along it)
    vec3 shading_normal;  // the interpolated vertex normal on the same side (no normal map)          // the triangle's geometric normal, facing the ray
    vec3 base_color;      // the material's factor times an ordinary texture at its finest level (a virtual or world-mapped slot: the factor)
    vec3 emissive;
    float metallic;
    float roughness;
    vec3 dielectric_f0;
    float dielectric_f90;
    bool unlit;
};

// Where a ray from `origin` must start off a surface at `position` with normal `normal` (seen from a camera at distance `distance`):
// RENDERER_RAY_OFFSET + RENDERER_RAY_OFFSET_SLOPE × the distance along the normal.
vec3 hit_ray_origin(vec3 position, vec3 normal, float distance)
{
    return position + normal * (RENDERER_RAY_OFFSET + RENDERER_RAY_OFFSET_SLOPE * distance);
}

// Whether the hit instance's material is double-sided (its back faces are surfaces too).
bool hit_two_sided(TraceHit hit, uint instances, uint materials)
{
    const GfxRendererInstance instance = load_instance(instances, hit.instance);
    return load_material(materials, instance.material).double_sided != 0u;
}

// The surface ray (`origin`, `direction`) met at `hit`.
HitSurface hit_surface(TraceHit hit, vec3 origin, vec3 direction, uint instances, uint materials, uint meshes, uint vertices, uint indices)
{
    const GfxRendererInstance instance = load_instance(instances, hit.instance);
    const GfxRendererMaterial material = load_material(materials, instance.material);
    const GfxRendererMesh mesh = load_mesh(meshes, hit.mesh);
    const uint corner = mesh.first_index + hit.triangle * 3u;
    const uvec3 vertex = mesh.first_vertex + uvec3(load_word(indices, corner), load_word(indices, corner + 1u), load_word(indices, corner + 2u));
    const vec3 weights = vec3(1.0 - hit.barycentrics.x - hit.barycentrics.y, hit.barycentrics);
    const vec2 uv = load_uv(vertices, vertex.x) * weights.x + load_uv(vertices, vertex.y) * weights.y + load_uv(vertices, vertex.z) * weights.z;

    HitSurface surface;
    surface.base_color = material.base_color.rgb;
    const GfxRendererTextureSlot slot = load_texture_slot(materials, instance.material, TEXTURE_SLOT_BASE_COLOR);
    if (slot.image_index != NO_TEXTURE && (slot.image_index & RENDERER_TEXTURE_VIRTUAL) == 0u && (material.world_mapped & 1u) == 0u)
    {
        surface.base_color *= sample_slot(slot, uv, vec2(0.0), vec2(0.0)).rgb;
    }
    surface.emissive = material.emissive;
    surface.metallic = material.metallic;
    surface.roughness = material.roughness;
    surface.dielectric_f0 = material.dielectric_f0;
    surface.dielectric_f90 = material.dielectric_f90;
    surface.unlit = material.shading_model == SHADING_MODEL_UNLIT;

    // The geometric normal (facing the ray) in the frame's space.
    const mat3x4 rows = mat3x4(instance.model_0, instance.model_1, instance.model_2);
    const vec3 a = vec4(load_position(vertices, vertex.x), 1.0) * rows;
    const vec3 b = vec4(load_position(vertices, vertex.y), 1.0) * rows;
    const vec3 c = vec4(load_position(vertices, vertex.z), 1.0) * rows;
    const vec3 normal = normalize(cross(b - a, c - a));
    surface.normal = dot(normal, direction) > 0.0 ? -normal : normal;
    // The interpolated vertex normal, through the instance's cofactor matrix as the resolve does, on the geometric normal's side.
    const vec3 local_normal = load_normal(vertices, vertex.x) * weights.x + load_normal(vertices, vertex.y) * weights.y + load_normal(vertices, vertex.z) * weights.z;
    const vec3 shading = apply_model_to_normal(instance_model(instance), local_normal);
    surface.shading_normal = dot(shading, shading) > 0.0 ? normalize(shading) : surface.normal;
    surface.shading_normal = dot(surface.shading_normal, surface.normal) < 0.0 ? -surface.shading_normal : surface.shading_normal;
    surface.position = origin + direction * hit.t;
    return surface;
}

// The transmittance of the air between a physical sky's sun and a point at height `height` (meters above the ground) — 0 where the
// planet hides the sun.
vec3 hit_sun_transmittance(GfxRendererAtmosphere atmosphere, uint transmittance, float height)
{
    const vec3 planet = vec3(0.0, atmosphere.bottom_radius + max(height, 0.0) * 0.001 + 0.001, 0.0);
    const float mu = dot(planet, atmosphere.sun_direction) / length(planet);
    return atmosphere_meets_ground(atmosphere, length(planet), mu) ? vec3(0.0) : atmosphere_transmittance(atmosphere, transmittance, length(planet), mu);
}

// Directional light `slot`'s irradiance (E / π: times a diffuse albedo, its radiance) at a hit surface, behind a shadow ray toward its
// center; a physical sky's sun dimmed by the air above the surface's height (`origin_height`: the frame origin's height).
vec3 hit_directional_irradiance(HitSurface surface, uint slot, uint constants, uint atmosphere_word, uint lights, uint transmittance, float origin_height)
{
    const GfxRendererLight light = load_light(lights, slot);
    const vec3 toward = -light.direction;
    const float cosine = dot(surface.normal, toward);
    if (cosine <= 0.0 || light.kind != LIGHT_KIND_DIRECTIONAL)
    {
        return vec3(0.0);
    }
    vec3 irradiance = light.intensity * (cosine / RENDERER_PI);
    if (atmosphere_word != NO_TEXTURE)
    {
        const GfxRendererAtmosphere atmosphere = gfx_load_renderer_atmosphere(constants, atmosphere_word);
        if ((atmosphere.flags & GPU_SKY_ATMOSPHERE) != 0u && slot == atmosphere.sun_light)
        {
            irradiance *= hit_sun_transmittance(atmosphere, transmittance, origin_height + surface.position.y);
        }
    }
    if (trace_any(hit_ray_origin(surface.position, surface.normal, 0.0), toward, 0.0, 1.0e30, RENDERER_TRACE_MASK_SHADOW))
    {
        return vec3(0.0);
    }
    return irradiance;
}

#endif
