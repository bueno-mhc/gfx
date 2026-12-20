// The bathymetry under the water's cells (gpu_water.cpp: what Water::set_bathymetry() lays), for the passes that sample it
// (push.count: how many bathymetries they see).
#ifndef GPU_XPBD_WATER_BED_GLSL
#define GPU_XPBD_WATER_BED_GLSL

#include "water.glsl"

// GpuBathymetry in gpu_water.cpp: a grid of heights.
const uint BATHYMETRY_WORDS = 8U;

// The bathymetry at the center of a level-0 cell.
float finest_bed(ivec2 finest_cell)
{
    const vec2 center = center_of(finest_cell, WATER.finest_cell_size);
    float bed = WATER.default_bed;
    for (int index = int(push.count) - 1; index >= 0; --index)
    {
        const uint record = uint(index) * BATHYMETRY_WORDS;
        const vec2 minimum = uintBitsToFloat(uvec2(gpu_words[WATER.bathymetries].words[record], gpu_words[WATER.bathymetries].words[record + 1U]));
        const float spacing = uintBitsToFloat(gpu_words[WATER.bathymetries].words[record + 2U]);
        const ivec2 counts = ivec2(gpu_words[WATER.bathymetries].words[record + 3U], gpu_words[WATER.bathymetries].words[record + 4U]);
        const uint first = gpu_words[WATER.bathymetries].words[record + 5U];
        precise const vec2 place = (center - minimum) / spacing;
        if (any(lessThan(place, vec2(-0.5))) || any(greaterThan(place, vec2(counts) - 0.5)))
        {
            continue;
        }
        const vec2 inside = clamp(place, vec2(0.0), vec2(counts - 1));
        const ivec2 low = min(ivec2(inside), max(counts - 2, ivec2(0)));
        const ivec2 high = min(low + 1, counts - 1);
        const vec2 share = inside - vec2(low);
        const float height_00 = gpu_floats[WATER.heights].values[first + uint(low.y * counts.x + low.x)];
        const float height_10 = gpu_floats[WATER.heights].values[first + uint(low.y * counts.x + high.x)];
        const float height_01 = gpu_floats[WATER.heights].values[first + uint(high.y * counts.x + low.x)];
        const float height_11 = gpu_floats[WATER.heights].values[first + uint(high.y * counts.x + high.x)];
        precise const float interpolated = mix(mix(height_00, height_10, share.x), mix(height_01, height_11, share.x), share.y);
        bed = interpolated;
        break;
    }
    precise const float rounded = floor(bed / BED_QUANTUM + 0.5) * BED_QUANTUM;
    return rounded;
}

// The cell of a level a ghost cell beyond the domain's edge mirrors (others: themselves).
int mirrored(int cell, int count)
{
    return cell < 0 ? -1 - cell : (cell >= count ? 2 * count - 1 - cell : cell);
}

#endif
