#version 450
layout(location = 0) in vec2 plane;

void main() {
    gl_Position = vec4(plane, 1.0, 1.0);
}
