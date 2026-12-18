#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 energy;
};
layout(location = 0) out vec4 result;

void main() {
    vec4 state = energy;
    while (state.x > energy.z) {
        state.x -= energy.y;
        state.w += energy.z;
    }
    result = state;
}
