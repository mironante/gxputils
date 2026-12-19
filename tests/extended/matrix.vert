#version 450
layout(binding = 16, row_major) uniform U { mat4 m; };
layout(location = 0) in vec4 p;
void main()
{
    gl_Position = p + vec4(m[1][0], m[2][1], m[3][2], m[0][3]);
}
