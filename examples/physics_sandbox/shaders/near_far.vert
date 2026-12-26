#version 460
// The water beyond the window: the simulation's tiles, an instance each, as the simulation gives them.
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "near_frame.glsl"

layout(location = 0) out vec3 world_position;
layout(location = 1) out vec3 world_normal;
layout(location = 2) out vec2 velocity;
layout(location = 3) out vec4 water; // depth, Froude number, shore, wet share
layout(location = 4) out float cell_size; // (for near_mesh_far.frag)

void main()
{
    // push: a the tiles, b their vertices, c whether the near water is drawn, e the height of the waves the cells are shown through
    // (near_mesh_far.frag, 0 otherwise),
    // f how much nearer its lines are.
    const GfxWaterTile tile = gfx_water_tile(push.a, gl_InstanceIndex);
    const GfxWaterVertex vertex = gfx_water_vertex(push.b, tile, gl_VertexIndex);
    world_position = vertex.position;
    world_normal = vertex.normal;
    velocity = vertex.velocity;
    cell_size = tile.cell_size;
    water = vec4(vertex.depth, vertex.froude, vertex.shore, vertex.wet);
    gl_Position = FRAME.view_projection * vec4(vertex.position, 1.0);
    if (push.e > 0.0)
    {
        // (The depth of a place nearer along the view, where the waves above it are passed.)
        const vec3 to_eye = FRAME.eye.xyz - vertex.position;
        const float away = max(length(to_eye), 0.1);
        const vec4 nearer = FRAME.view_projection * vec4(vertex.position + to_eye * min(push.e / max(abs(to_eye.y), 0.05 * away), 0.5), 1.0);
        gl_Position.z = nearer.z / nearer.w * gl_Position.w;
    }
    gl_Position.z *= 1.0 + push.f; // (its lines, as near_patch.tese has them)

    // (A tile inside the window whole: none of it is drawn.)
    const vec2 low = tile.minimum - FRAME.window.xy - 0.5;
    const vec2 high = tile.minimum + vec2(tile.cells) * tile.cell_size - FRAME.window.xy - FRAME.window.z + 0.5;
    if (push.c != 0u && all(greaterThan(low, vec2(0.0))) && all(lessThan(high, vec2(0.0))))
    {
        gl_Position = vec4(0.0, 0.0, -1.0, 1.0);
    }
}
