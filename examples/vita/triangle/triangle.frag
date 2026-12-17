#version 450
layout(location = 0) in vec4 color;
layout(location = 1) in vec4 bias;
layout(binding = 0) uniform Settings { vec4 tint; };
layout(location = 0) out vec4 result;

void main() {
    result = color * tint + bias;
}
