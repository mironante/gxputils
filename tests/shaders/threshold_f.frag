#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 levels;
};
layout(location = 0) out vec4 result;

void main() {
    if (levels.x > levels.z) {
        result = levels;
    } else {
        result = levels.zwxy;
    }
}
