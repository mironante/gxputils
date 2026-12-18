#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 surface;
    vec4 weight;
    vec4 haze;
};
layout(location = 0) out vec4 result;

void main() {
    result = surface * weight + haze;
}
