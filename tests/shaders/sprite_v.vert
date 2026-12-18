#version 450
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 uv;
layout(location = 2) out vec2 tex;

void main() {
    gl_Position = position;
    tex = uv;
}
