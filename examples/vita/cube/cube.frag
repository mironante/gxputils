#version 330 core
in vec2 tex;
uniform sampler2D surface;
uniform vec4 tint;
out vec4 color;

void main() {
    color = texture(surface, tex) * tint;
}
