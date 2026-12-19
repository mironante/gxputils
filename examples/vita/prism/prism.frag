#version 450
layout(location = 2) in vec2 uv;
layout(binding = 0) uniform sampler2D surface;
layout(binding = 17) uniform FragmentUniforms { vec4 tint; };
layout(location = 0) out vec4 color;
void main() {
    // The low byte controls opacity. The high byte biases the highlights.
    uint style = uint(tint.w);
    float opacity = float(style & 255u) * 0.00392156863;
    float shine = float(style >> 8u) * 0.00392156863;
    vec4 surfaceColor = texture(surface, uv);
    vec3 light = surfaceColor.rgb * tint.rgb;
    vec3 flash = surfaceColor.rgb * surfaceColor.rgb * shine;
    color = vec4(light + flash, surfaceColor.a * opacity);
}
