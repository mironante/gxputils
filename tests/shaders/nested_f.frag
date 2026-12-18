#version 450
layout(binding = 17) uniform FragmentUniforms {
    vec4 bands;
};
layout(location = 0) out vec4 result;

void main() {
    vec4 color = bands;
    if (bands.x > bands.y) {
        if (bands.z > bands.w) color = bands.yzwx;
        else color = bands.wxyz;
    }
    result = color;
}
