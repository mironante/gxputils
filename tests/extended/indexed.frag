#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint; };
layout(location = 0) out vec4 color;

void main() {
    int i = int(uv.x * 0.5 + 1.25);
    uint bits = (uint(i) + 0x80000000u) * 3u;
    uint sign = bits >> 31u;
    bits ^= 0x80000000u;
    int q = -7 / int((bits & 254u) | sign);
    int r = -7 % 3;
    vec4 weights = vec4(0.0);
    weights[i] = float(q * r);
    for (int j = 0; j < 2; ++j) {
        weights[i] -= 0.5;
    }
    vec4 colors[2] = vec4[2](vec4(0.0), vec4(0.0));
    colors[i] = tint;
    color = texture(surface, uv * weights[i]) * colors[i];
}
