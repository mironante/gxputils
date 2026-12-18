#version 450
layout(binding = 16) uniform VertexUniforms {
    vec4 gain;
    vec4 biasValue;
};
layout(location = 0) in vec4 coord;

void main() {
    gl_Position = coord * gain + biasValue;
}
