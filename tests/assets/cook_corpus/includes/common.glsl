// Included by glow.frag (no sidecar: not an asset of its own).
vec4 glow(vec2 position, float strength)
{
    return vec4(position * strength, 0.5, 1.0);
}
