#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D ink;
layout(location = 0) out vec4 result;

void main() {
    result = texture(ink, uv) * uv.xyxy;
}
