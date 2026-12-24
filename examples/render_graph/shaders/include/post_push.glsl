// The push constants of the post passes (PostPush in render_graph_examples.pipelines): which textures they read and write,
// where, and a few numbers each pass reads its own way.
layout(push_constant) uniform Push
{
    uint source;        // sampled index
    uint second;        // sampled index
    uint third;         // sampled index
    uint destination;   // storage index
    uint sampler_index; // a linear, clamped sampler
    uint mode;
    uint frame;
    uint flags;
    ivec2 offset;       // where the pass writes in the destination
    uvec2 size;         // how much it writes
    vec4 parameters;
    vec4 more;
} push;

// The texture coordinates of the center of destination pixel @p pixel (relative to the written area).
vec2 pixel_uv(uvec2 pixel)
{
    return (vec2(pixel) + 0.5) / vec2(push.size);
}
