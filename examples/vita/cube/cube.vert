#version 330 core
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 uv;
uniform mat4 mvp;
out vec2 tex;

void main() {
    gl_Position = mvp * position;
    tex = uv;
}
