#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 interval;
};
layout(location = 0) out vec4 result;

void main() {
    float value = interval.x;
    for (; value > interval.z; value -= interval.y) {}
    result = vec4(value, interval.yzw);
}
