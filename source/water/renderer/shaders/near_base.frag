#version 460
layout(location = 0) in vec4 height_flow;
layout(location = 1) in vec4 shares;
layout(location = 0) out vec4 result_height_flow;
layout(location = 1) out vec4 result_shares;

void main()
{
    result_height_flow = height_flow;
    result_shares = shares;
}
