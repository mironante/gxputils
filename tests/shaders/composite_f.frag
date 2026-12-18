#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D image;
layout(binding = 17) uniform FragmentUniforms {
    vec4 gain;
    vec4 bias;
};
layout(location = 0) out vec4 result;

void main() {
    result = texture(image, uv) * gain + bias;
}
