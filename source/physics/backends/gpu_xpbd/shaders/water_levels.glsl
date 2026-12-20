// Water between tiles of neighboring levels (docs/water-design.md A5), shared by water_ghosts.comp and water_tiles.comp: a
// cell's water as its surface and its velocity (a lake at rest keeps one surface over any bed, on any level), read from
// push.source and the fields.
#ifndef GPU_XPBD_WATER_LEVELS_GLSL
#define GPU_XPBD_WATER_LEVELS_GLSL

// A cell's water: wet or not (a film counts as dry), its surface, its velocity.
struct CellWater
{
    bool wet;
    float surface;
    vec2 velocity;
};

CellWater water_at(uint slot, uint value)
{
    const float depth = gpu_floats[push.source].values[state_word(slot, DEPTH, value)];
    const vec2 momentum = vec2(gpu_floats[push.source].values[state_word(slot, MOMENTUM_X, value)],
                               gpu_floats[push.source].values[state_word(slot, MOMENTUM_Z, value)]);
    precise const float surface = gpu_floats[WATER.fields].values[field_word(slot, SOLID_BED, value)] +
                                  gpu_floats[WATER.fields].values[field_word(slot, DISPLACEMENT, value)] + depth;
    return CellWater(depth > WATER.dry_depth, surface, water_velocity(depth, momentum, WATER.dry_depth));
}

// Four cells as one of the level above: the mean surface and the mean velocity of the wet ones. (The mean as the first's
// and the mean difference to it: exactly their surface when they share one.)
CellWater mean_water(CellWater from[4])
{
    CellWater mean = CellWater(false, 0.0, vec2(0.0));
    precise float rise = 0.0;
    vec2 velocity = vec2(0.0);
    float count = 0.0;
    for (int index = 0; index < 4; ++index)
    {
        if (!from[index].wet)
        {
            continue;
        }
        if (!mean.wet)
        {
            mean.wet = true;
            mean.surface = from[index].surface;
        }
        rise += from[index].surface - mean.surface;
        velocity += from[index].velocity;
        count += 1.0;
    }
    if (mean.wet)
    {
        precise const float surface = mean.surface + rise / count;
        mean.surface = surface;
        mean.velocity = velocity / count;
    }
    return mean;
}

float limited(float a, float b)
{
    return a * b <= 0.0 ? 0.0 : (abs(a) < abs(b) ? a : b);
}

// The slope of a cell's water between its neighbors along an axis, per cell (surface, velocity along x and z), limited; none
// beside a dry one.
vec3 water_slope(CellWater before, CellWater here, CellWater after)
{
    if (!before.wet || !here.wet || !after.wet)
    {
        return vec3(0.0);
    }
    precise const vec3 low = vec3(here.surface - before.surface, here.velocity - before.velocity);
    precise const vec3 high = vec3(after.surface - here.surface, after.velocity - here.velocity);
    return vec3(limited(low.x, high.x), limited(low.y, high.y), limited(low.z, high.z));
}

#endif
