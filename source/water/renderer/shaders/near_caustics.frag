#version 460
layout(location = 0) in vec2 left_at;
layout(location = 1) in vec2 arrived_at;
layout(location = 0) out float result;

float area(vec2 at)
{
    const vec2 x = dFdx(at);
    const vec2 y = dFdy(at);
    return abs(x.x * y.y - x.y * y.x);
}

void main()
{
    result = min(area(left_at) / max(area(arrived_at), 1.0e-9), 12.0);
}
