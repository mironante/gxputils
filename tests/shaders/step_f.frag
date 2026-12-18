#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 bounds;
};
layout(location = 0) out vec4 result;

void main() {
    float value = bounds.x;
    if (bounds.y < bounds.z) value = bounds.w;
    result = vec4(value, bounds.yzw);
}
