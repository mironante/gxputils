#version 450
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 uv;
layout(row_major, binding = 16) uniform VertexUniforms { mat4 mvp; };
layout(location = 2) out vec2 texcoord0;

void main() {
    gl_Position = mvp * position;
    texcoord0 = uv;
}
