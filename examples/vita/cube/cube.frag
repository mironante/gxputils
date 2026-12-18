#version 450
layout(location = 2) in vec2 texcoord0;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint; };
layout(location = 0) out vec4 color;

void main() {
    color = texture(surface, texcoord0) * tint;
}
