// The push constants of the scene's draws (ScenePush in render_graph_examples.pipelines).
layout(push_constant) uniform Push
{
    uint constants; // the frame's constants (storage buffer)
    uint vertices;  // the meshes' vertices (storage buffer: position, normal)
    uint indices;   // the meshes' indices (storage buffer)
    uint instance;  // the instance drawn
    uint view;      // the view drawn from
    uint mode;      // SHADING_LIT, SHADING_TOON, SHADING_HAZE
    uint flags;     // FLAG_DISSOLVE: instances with a dissolve threshold dissolve
    float time;     // seconds since the first frame
} push;

const uint SHADING_LIT = 0u;
const uint SHADING_TOON = 1u;
const uint SHADING_HAZE = 2u;
const uint FLAG_DISSOLVE = 1u;
