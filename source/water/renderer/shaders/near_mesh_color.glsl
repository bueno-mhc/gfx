// The color of a triangle by its size (NearWaterMesh), the same for the window's and for the simulation's: by how many sides of it a meter
// holds, a level each time that doubles. Gray 2 m, violet 1 m, blue 50 cm, cyan 25 cm, green 12 cm, yellow 6 cm, red 3 cm.
vec3 mesh_color(float sides_a_meter)
{
    const vec3 colors[7] = vec3[7](vec3(0.45, 0.45, 0.50), vec3(0.62, 0.20, 1.0), vec3(0.10, 0.22, 1.0), vec3(0.0, 0.75, 1.0), vec3(0.10, 0.95, 0.25), vec3(1.0, 0.85, 0.05),
                                   vec3(1.0, 0.10, 0.06));
    const float at = clamp(log2(max(sides_a_meter, 1.0e-3)) + 1.0, 0.0, 6.0);
    const int low = min(int(at), 5);
    return mix(colors[low], colors[low + 1], at - float(low));
}
