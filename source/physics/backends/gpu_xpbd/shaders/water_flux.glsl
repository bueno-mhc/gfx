// The flux of shallow water through a face (docs/water-design.md A3), shared by water_update.comp and water_seams.comp so
// that both find the same bits. The including pass gathers the cells in shared memory first:
//   shared vec4 cells[]         surface (bed, displacement and depth), depth, velocity along x and z;
//   shared uint open_shares[]   their open shares;
//   shared uint marks[]         their marks.
#ifndef GPU_XPBD_WATER_FLUX_GLSL
#define GPU_XPBD_WATER_FLUX_GLSL

const uint RUSANOV = 1U; // WaterFlux

// The water on one side of a face.
struct FaceState
{
    float surface;
    float depth;
    float across; // velocity across the face (along the axis)
    float along;  // velocity along the face
};

// What passes a face: the mass, the momentum across it as each side sees it (less the hydrostatic pressure of that side's
// depth above the face), and the momentum along it.
struct FaceFlux
{
    float mass;
    float across_low;  // for the cell before the face
    float across_high; // for the cell after it
    float along;
};

float minmod(float a, float b)
{
    return a * b <= 0.0 ? 0.0 : (abs(a) < abs(b) ? a : b);
}

// The share of the width of the face after a cell along an axis that is open.
float share_after(uint place, uint stride, bool along_x)
{
    return min(open_share(open_shares[place], along_x), open_share(open_shares[place + stride], along_x));
}

// The weir (its boundary + 1, 0: none) on the face after a cell along an axis.
uint weir_after(uint place, bool along_x)
{
    return (marks[place] >> (along_x ? 16U : 24U)) & 0xFFU;
}

// A cell's states at its two faces along an axis (stride: the next cell's place) and its surface's slope (its difference
// across the cell): none beside a dry cell, a weir, a closed face or a fall (a surface below the other cell's bed: a slope
// between them would stand for ground that is not there, and hold water back at the brink).
void face_states(uint place, uint stride, bool along_x, float half_ratio, out FaceState low, out FaceState high, out float surface_slope)
{
    const vec4 before = along_x ? cells[place - stride].xyzw : cells[place - stride].xywz;
    const vec4 here = along_x ? cells[place].xyzw : cells[place].xywz;
    const vec4 after = along_x ? cells[place + stride].xyzw : cells[place + stride].xywz;
    precise vec4 slope = vec4(0.0);
    const bool falls = min(before.x, after.x) <= here.x - here.y || here.x <= max(before.x - before.y, after.x - after.y);
    if (!falls && min(here.y, min(before.y, after.y)) > WATER.dry_depth && (weir_after(place - stride, along_x) | weir_after(place, along_x)) == 0U &&
        min(share_after(place - stride, stride, along_x), share_after(place, stride, along_x)) > 0.0)
    {
        precise const vec4 from_before = here - before;
        precise const vec4 to_after = after - here;
        slope = vec4(minmod(from_before.x, to_after.x), minmod(from_before.y, to_after.y), minmod(from_before.z, to_after.z),
                     minmod(from_before.w, to_after.w));
    }
    precise const float low_depth = here.y - 0.5 * slope.y;
    precise const float high_depth = here.y + 0.5 * slope.y;
    precise const float low_across = here.z - 0.5 * slope.z;
    precise const float high_across = here.z + 0.5 * slope.z;
    precise const float rise = -half_ratio * (high_depth * high_across - low_depth * low_across);
    precise const float across_change = -half_ratio * (here.z * slope.z + WATER.gravity * slope.x);
    precise const float along_change = -half_ratio * (here.z * slope.w);
    precise const float low_surface = here.x - 0.5 * slope.x + rise;
    precise const float high_surface = here.x + 0.5 * slope.x + rise;
    precise const float low_after = max(low_depth + rise, 0.0);
    precise const float high_after = max(high_depth + rise, 0.0);
    precise const float low_across_after = low_across + across_change;
    precise const float high_across_after = high_across + across_change;
    precise const float low_along = here.w - 0.5 * slope.w + along_change;
    precise const float high_along = here.w + 0.5 * slope.w + along_change;
    low = FaceState(low_surface, low_after, low_across_after, low_along);
    high = FaceState(high_surface, high_after, high_across_after, high_along);
    surface_slope = slope.x;
}

// The push of water meeting a wall, beyond its hydrostatic pressure: the discharge that cannot pass, times the waves'
// speed.
float wall_push(float depth, float stopped)
{
    precise const float push_back = sqrt(WATER.gravity * depth) * stopped;
    return push_back;
}

// What runs against ground that stands higher than its head (its surface and the height its speed takes it to) stops there.
float stopped_push(FaceState side, float face_bed, float toward)
{
    if (toward <= 0.0 || side.depth <= WATER.dry_depth || side.surface + toward * toward / (2.0 * max(WATER.gravity, 1e-3)) >= face_bed)
    {
        return 0.0;
    }
    return wall_push(side.depth, side.depth * toward);
}

// The most that passes a meter of an opening: critical flow at the energy of the water before it.
float critical_discharge(float depth, float across, out float speed)
{
    const float head = depth + across * across / (2.0 * max(WATER.gravity, 1e-3));
    speed = sqrt(WATER.gravity * head * (2.0 / 3.0));
    return (2.0 / 3.0) * head * speed;
}

// Less than what comes passes a face: what does leaves with the velocity it has and enters with the speed of the opening,
// the rest stops against it.
FaceFlux throttled_flux(FaceState low, FaceState high, float mass, float speed)
{
    const bool forward = mass >= 0.0;
    precise const float across_low = mass * (forward ? low.across : -speed) + wall_push(low.depth, low.depth * low.across - mass);
    precise const float across_high = mass * (forward ? speed : high.across) + wall_push(high.depth, mass - high.depth * high.across);
    precise const float along = mass * (forward ? low.along : high.along);
    return FaceFlux(mass, across_low, across_high, along);
}

// Over a weir: its discharge from the head of the higher side above its crest, less where the lower side drowns it
// (Villemonte 1947); below its crest, a wall.
FaceFlux weir_flux(FaceState low, FaceState high, WaterBoundary weir)
{
    const bool forward = low.surface >= high.surface;
    const FaceState upstream = forward ? low : high;
    const FaceState downstream = forward ? high : low;
    const float crest = max(weir.level, max(low.surface - low.depth, high.surface - high.depth));
    const float head = upstream.surface - crest;
    float passing = 0.0;
    float falling = 0.0;
    if (head > 0.0 && upstream.depth > WATER.dry_depth)
    {
        // (From the difference of the heads: none between equal ones, where a division of a head by itself may not give 1.)
        const float drowned = 1.0 - min((upstream.surface - max(downstream.surface, crest)) / head, 1.0);
        const float kept = drowned > 0.0 ? pow(max(1.0 - drowned * sqrt(drowned), 0.0), 0.385) : 1.0;
        passing = weir.discharge * sqrt(WATER.gravity) * head * sqrt(head) * kept;
        falling = sqrt(WATER.gravity * head * (2.0 / 3.0)); // the critical speed over the crest
    }
    return throttled_flux(low, high, forward ? passing : -passing, falling);
}

// A wall: nothing passes, and the water stops against it.
FaceFlux blocked_flux(FaceState low, FaceState high)
{
    return FaceFlux(0.0, wall_push(low.depth, low.depth * low.across), wall_push(high.depth, -high.depth * high.across), 0.0);
}

// The flux through the face between two states (low: before the face along the axis). A face open in part lets the same water
// through as an open one, as long as it fits: no more than critical flow through its open width (what the posts in it take
// from the water is their drag, in water_update.comp).
FaceFlux face_flux(FaceState low, FaceState high, float share, uint weir)
{
    if (weir != 0U)
    {
        return weir_flux(low, high, gpu_water_boundaries[WATER.boundaries].boundaries[weir - 1U]);
    }
    const float g = WATER.gravity;
    precise const float face_bed = max(low.surface - low.depth, high.surface - high.depth);
    precise const float low_depth = max(0.0, low.surface - face_bed);
    precise const float high_depth = max(0.0, high.surface - face_bed);
    precise const float low_stopped = low_depth <= 0.0 ? stopped_push(low, face_bed, low.across) : 0.0;
    precise const float high_stopped = high_depth <= 0.0 ? stopped_push(high, face_bed, -high.across) : 0.0;
    if (low_depth <= 0.0 && high_depth <= 0.0)
    {
        return FaceFlux(0.0, low_stopped, high_stopped, 0.0);
    }

    // The fastest waves to each side.
    precise const float low_wave = sqrt(g * low_depth);
    precise const float high_wave = sqrt(g * high_depth);
    precise float slowest_speed;
    precise float fastest_speed;
    if (high_depth <= 0.0)
    {
        slowest_speed = low.across - low_wave;
        fastest_speed = low.across + 2.0 * low_wave;
    }
    else if (low_depth <= 0.0)
    {
        slowest_speed = high.across - 2.0 * high_wave;
        fastest_speed = high.across + high_wave;
    }
    else
    {
        precise const float low_root = sqrt(low_depth);
        precise const float high_root = sqrt(high_depth);
        precise const float mean_speed = (low_root * low.across + high_root * high.across) / (low_root + high_root);
        precise const float mean_wave = sqrt(0.5 * g * (low_depth + high_depth));
        slowest_speed = min(low.across - low_wave, mean_speed - mean_wave);
        fastest_speed = max(high.across + high_wave, mean_speed + mean_wave);
    }
    if (WATER.flux == RUSANOV)
    {
        fastest_speed = max(abs(low.across) + low_wave, abs(high.across) + high_wave);
        slowest_speed = -fastest_speed;
    }
    slowest_speed = min(slowest_speed, 0.0);
    fastest_speed = max(fastest_speed, 0.0);
    precise const float spread = fastest_speed - slowest_speed;
    if (spread <= 0.0)
    {
        return FaceFlux(0.0, low_stopped, high_stopped, 0.0);
    }

    // HLL on the mass and the momentum across the face less the pressure g low_depth^2 / 2 (zero at rest, exactly).
    precise const float low_mass = low_depth * low.across;
    precise const float high_mass = high_depth * high.across;
    precise const float pressure_step = 0.5 * g * (high_depth - low_depth) * (high_depth + low_depth);
    precise const float low_momentum = low_mass * low.across;
    precise const float high_momentum = high_mass * high.across + pressure_step;
    precise const float speeds = slowest_speed * fastest_speed;
    precise const float mass = (fastest_speed * low_mass - slowest_speed * high_mass + speeds * (high_depth - low_depth)) / spread;
    precise const float across = (fastest_speed * low_momentum - slowest_speed * high_momentum + speeds * (high_mass - low_mass)) / spread;
    if (share < 1.0)
    {
        float speed;
        const bool forward = mass >= 0.0;
        precise const float most = share * (forward ? critical_discharge(low_depth, low.across, speed) : critical_discharge(high_depth, high.across, speed));
        if (abs(mass) > most)
        {
            return throttled_flux(low, high, forward ? most : -most, speed);
        }
    }
    precise const float across_low = across + low_stopped;
    precise const float across_high = (across - pressure_step) + high_stopped;
    precise const float along = mass * (mass >= 0.0 ? low.along : high.along);
    return FaceFlux(mass, across_low, across_high, along);
}

#endif
