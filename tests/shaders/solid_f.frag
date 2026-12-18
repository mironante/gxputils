#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 pigment;
};
layout(location = 0) out vec4 result;

void main() {
    result = pigment;
}
