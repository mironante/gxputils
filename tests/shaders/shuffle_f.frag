#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 channels;
};
layout(location = 0) out vec4 result;

void main() {
    result = channels.wzyx;
}
